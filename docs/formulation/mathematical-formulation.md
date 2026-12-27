# Mathematical Formulation of the GTEP Optimization Problem

> **GTOpt** solves a multi-stage, multi-scenario **Generation and Transmission
> Expansion Planning (GTEP)** problem formulated as a sparse linear program
> (LP/MIP). This document describes the complete mathematical formulation in
> detail.

> **Rendering note:** This document uses [GitHub Flavored Markdown LaTeX math](https://docs.github.com/en/get-started/writing-on-github/working-with-advanced-formatting/writing-mathematical-expressions).
> View it on GitHub or in a Markdown renderer with math support.
> In VS Code, install the **Markdown Preview Enhanced** extension and enable `markdown-preview-enhanced.enableEHTML`.
> All display formulas use `$$...$$` blocks and all inline symbols use `$...$` notation.

## Table of Contents

1. [Overview](#1-overview)
2. [Notation and Sets](#2-notation-and-sets)
3. [Compact Formulation](#3-compact-formulation)
4. [Objective Function](#4-objective-function)
5. [Constraints by Component](#5-constraints-by-component)
   - [5.1 Bus Power Balance](#51-bus-power-balance)
   - [5.2 Generator Constraints](#52-generator-constraints)
   - [5.3 Generator Profile Constraints](#53-generator-profile-constraints)
   - [5.4 Demand Constraints](#54-demand-constraints)
   - [5.4 bis Demand Profile Constraints](#54-bis-demand-profile-constraints)
   - [5.5 Transmission Line Constraints](#55-transmission-line-constraints)
   - [5.6 Kirchhoff Voltage Law (DC OPF)](#56-kirchhoff-voltage-law-dc-opf)
   - [5.6 bis LinDistFlow Distribution Network](#56-bis-lindistflow-distribution-network)
   - [5.6 ter AC Validation of the DC Dispatch](#56-ter-ac-validation-of-the-dc-dispatch)
   - [5.7 Battery / Energy Storage Constraints](#57-battery--energy-storage-constraints)
   - [5.8 Converter Constraints](#58-converter-constraints)
   - [5.9 Reserve Constraints](#59-reserve-constraints)
   - [5.9 bis Reserve Market](#59-bis-reserve-market-offer-book-priority-pay-as-bid)
   - [5.10 Hydro Cascade Constraints](#510-hydro-cascade-constraints)
   - [5.10 bis Hydro Pump](#510-bis-hydro-pump)
   - [5.10 ter Reservoir Discharge Limit](#510-ter-reservoir-discharge-limit)
   - [5.11 Capacity Expansion Constraints](#511-capacity-expansion-constraints)
   - [5.12 User Constraints](#512-user-constraints)
   - [5.13 Water Rights (FlowRight and VolumeRight)](#513-water-rights-flowright-and-volumeright)
   - [5.14 LNG Terminal](#514-lng-terminal)
   - [5.14 bis Emission Zone, Cap, and Allowance-Pool Banking](#514-bis-emission-zone-cap-and-allowance-pool-banking)
   - [5.15 Unit Commitment (3-bin)](#515-unit-commitment-3-bin)
   - [5.15 bis Power-Based Unit Commitment](#515-bis-power-based-unit-commitment-uc_formulation--power_based)
   - [5.16 Commitment on Non-Chronological Stages](#516-commitment-on-non-chronological-stages-block-formulation)
   - [5.17 Inertia Zone and Provision](#517-inertia-zone-and-provision)
   - [5.18 Energy Carriers (Thermal, Hydrogen, Ammonia)](#518-energy-carriers-thermal-hydrogen-ammonia)
   - [5.19 Gas Network (Nodes, Pipes, Compressors, Gas Turbines)](#519-gas-network-nodes-pipes-compressors-gas-turbines)
   - [5.20 Plant Configuration Groups](#520-plant-configuration-groups)
   - [5.21 Data Center (Token Market)](#521-data-center-token-market)
   - [5.22 Operating Map](#522-operating-map)
6. [Scaling and Solver Options](#6-scaling-and-solver-options)
   - [6.1 Objective Scaling](#61-objective-scaling)
   - [6.2 Voltage Angle Scaling](#62-voltage-angle-scaling)
   - [6.3 Variable Scaling](#63-variable-scaling)
   - [6.3 bis Row Equilibration](#63-bis-row-equilibration)
   - [6.4 Key Options Affecting the Formulation](#64-key-options-affecting-the-formulation)
   - [6.5 Modeling Modes Summary](#65-modeling-modes-summary)
   - [6.6 Stochastic Dual Dynamic Programming (SDDP)](#66-stochastic-dual-dynamic-programming-sddp)
   - [6.7 Apertures — Backward-Pass Scenario Sampling](#67-apertures--backward-pass-scenario-sampling)
   - [6.8 SDDP Benders Cuts](#68-sddp-benders-cuts)
   - [6.9 Boundary Cuts and Future Cost](#69-boundary-cuts-and-future-cost)
   - [6.10 Hot Start](#610-hot-start)
   - [6.11 Solver Timeouts](#611-solver-timeouts)
   - [6.12 Monolithic vs SDDP Equivalence](#612-monolithic-vs-sddp-equivalence)
   - [6.13 Elastic Filter and Feasibility](#613-elastic-filter-and-feasibility)
   - [6.14 Cascade Solver — Multi-Level Decomposition](#614-cascade-solver--multi-level-decomposition)
7. [Mapping: JSON Fields → Mathematical Symbols](#7-mapping-json-fields--mathematical-symbols)
8. [Cross-References](#8-cross-references)
9. [References](#9-references)

---

## 1. Overview

The GTEP problem finds the minimum-cost combination of:

- **Operational decisions (OPEX)** — how much each generator produces in every
  time block, which loads to curtail if capacity is insufficient, and how much
  power flows on each transmission line.
- **Investment decisions (CAPEX)** — how many capacity expansion modules to
  build for generators, demands, lines, and batteries across multi-year
  planning stages.

This is a classical problem in power system planning, extensively studied in
the literature [[1]](#ref1) [[2]](#ref2) [[3]](#ref3) [[16]](#ref16). The GTOpt formulation
builds on the FESOP (Fabulous Energy System Optimizer) framework
[[4]](#ref4), which extended traditional long-term operational planning
(as implemented in PLP-type hydrothermal coordination tools [[5]](#ref5)
[[6]](#ref6)) to include capacity expansion, variable renewable energy
representation, and modern flexibility mechanisms such as battery storage
and spinning reserve constraints.

The problem is formulated as a **sparse linear program** (LP) over a
three-level time hierarchy:

```math
\text{Scenario} \;\supset\; \text{Stage} \;\supset\; \text{Block}
```

- **Block** $b \in \mathcal{B}$ — smallest time unit (typically 1 hour) with
  duration $\Delta_b$ in hours.
- **Stage** $t \in \mathcal{T}$ — investment period grouping consecutive
  blocks. Capacity decisions at stage $t$ persist to subsequent stages.
- **Scenario** $s \in \mathcal{S}$ — a possible future realization (e.g.,
  hydrology, demand level) weighted by probability $\pi_s$.

The solver minimizes the total **expected discounted cost** across all
scenarios, stages, and blocks.

---

## 2. Notation and Sets

### Sets

| Symbol | Description |
|--------|-------------|
| $\mathcal{S}$ | Set of scenarios, indexed by $s$ |
| $\mathcal{T}$ | Set of stages (investment periods), indexed by $t$ |
| $\mathcal{B}_t$ | Set of blocks in stage $t$, indexed by $b$ |
| $\mathcal{N}$ | Set of buses (electrical nodes), indexed by $n$ |
| $\mathcal{G}$ | Set of generators, indexed by $g$ |
| $\mathcal{D}$ | Set of demands (loads), indexed by $d$ |
| $\mathcal{L}$ | Set of transmission lines, indexed by $l$ |
| $\mathcal{E}$ | Set of batteries (energy storage), indexed by $e$ |
| $\mathcal{V}$ | Set of converters, indexed by $v$ |
| $\mathcal{Z}$ | Set of reserve zones, indexed by $z$ |
| $\mathcal{P}$ | Set of reserve provisions, indexed by $p$ |
| $\mathcal{J}$ | Set of junctions (hydraulic nodes), indexed by $j$ |
| $\mathcal{W}$ | Set of waterways, indexed by $w$ |
| $\mathcal{R}$ | Set of reservoirs, indexed by $r$ |
| $\mathcal{U}$ | Set of turbines, indexed by $u$ |
| $\mathcal{F}$ | Set of fixed flows (inflows/releases), indexed by $f$ |
| $\mathcal{I}$ | Set of filtrations (seepage), indexed by $i$ |
| $\mathcal{H}$ | Set of hydro pumps, indexed by $h$ |
| $\mathcal{DL}$ | Set of reservoir discharge-limit elements, indexed by $\ell$ |
| $\mathcal{FR}$ | Set of flow rights (flow-based water rights), indexed by $i$ |
| $\mathcal{VR}$ | Set of volume rights (volume-based water rights), indexed by $o$ |
| $\mathcal{LNG}$ | Set of LNG terminals, indexed by $\tau$ |
| $\mathcal{UC}$ | Set of generators with 3-bin unit commitment, indexed by $g$ |
| $\mathcal{SC}$ | Set of generators with simple commitment, indexed by $g$ |
| $\mathcal{IZ}$ | Set of inertia zones, indexed by $z$ |
| $\mathcal{IP}$ | Set of inertia provisions, indexed by $p$ |
| $\mathcal{EM}$ | Set of pollutants (`Emission`), indexed by $\epsilon$ |
| $\mathcal{EZ}$ | Set of emission zones, indexed by $z$ |
| $\mathcal{ES}$ | Set of emission sources (generator → zone → pollutant), indexed by $\nu$ |
| $\mathcal{CN}$ | Set of carrier nodes (`ThermalNode`, `HydrogenNode`, `AmmoniaNode`), indexed by $n$ |
| $\mathcal{CC}$ | Set of carrier converters (`CarrierConverter`), indexed by $c$ |
| $\mathcal{CS}$ | Set of carrier storages (`ThermalStorage`, `HydrogenStorage`, `AmmoniaStorage`), indexed by $k$ |
| $\mathcal{PL}$ | Set of plants (configuration groups, `Plant`), indexed by $\psi$ |
| $\mathcal{X}$ | Set of user decision variables (`DecisionVariable`), indexed by $i$ |
| $\mathcal{C}^{\text{user}}$ | Set of user constraints (`UserConstraint`), indexed by $k$ |
| $\mathcal{B}^{(k)}_t$ | $k$-th 24 h window of the blocks of stage $t$ (`daily_sum`, `max_cycles_day`) |
| $\mathcal{G}_n$ | Generators connected to bus $n$ |
| $\mathcal{D}_n$ | Demands connected to bus $n$ |
| $\mathcal{L}_n^+$ | Lines where bus $n$ is the receiving end |
| $\mathcal{L}_n^-$ | Lines where bus $n$ is the sending end |

### Parameters

| Symbol | JSON field | Description | Unit |
|--------|-----------|-------------|------|
| $\pi_s$ | `probability_factor` | Scenario probability weight | — |
| $\delta_t$ | `discount_factor` | Stage discount factor | — |
| $\Delta_b$ | `duration` | Block duration | hours |
| $r$ | `annual_discount_rate` | Annual discount rate | — |
| $\sigma$ | `scale_objective` | Objective scaling divisor (default 1000) | — |
| $\sigma_\theta$ | `scale_theta` | Voltage angle enlargement, $\theta^{\text{LP}} = \sigma_\theta \theta$ (unset: auto $1/(3\operatorname{median}(X/V^2))$; 1 = rad, 1000 = mrad) | — |
| $c_{g,s,t,b}$ | `gcost` | Generator variable cost (optionally per scenario) | \$/MWh |
| $c_d^{\text{fail}}$ | `demand_fail_cost` | Load curtailment penalty | \$/MWh |
| $c_l$ | `tcost` | Line transfer cost | \$/MWh |
| $\overline{P}_g$ | `pmax` / `capacity` | Generator max output | MW |
| $\underline{P}_g$ | `pmin` | Generator min output | MW |
| $\overline{L}_d$ | `lmax` | Maximum demand (load) | MW |
| $\overline{F}_l^{ab}$ | `tmax_ab` | Line capacity $a \to b$ | MW |
| $\overline{F}_l^{ba}$ | `tmax_ba` | Line capacity $b \to a$ | MW |
| $X_l$ | `reactance` | Line reactance | Ω (p.u. when $V = 1$) |
| $\tau_l$ | `tap_ratio` | Off-nominal tap ratio (transformer) | p.u. |
| $\varphi_l$ | `phase_shift_deg` | Phase-shift angle (PST) | degrees |
| $\lambda_g$ | `lossfactor` (gen) | Generator injection loss fraction | — |
| $\lambda_d$ | `lossfactor` (demand) | Demand withdrawal loss fraction | — |
| $\lambda_l$ | `lossfactor` (line) | Line transmission loss fraction | — |
| $\phi_g(b)$ | `generator_profile` | Generator capacity profile factor | — |
| $\eta_e^{\text{in}}$ | `input_efficiency` | Battery charge efficiency | — |
| $\eta_e^{\text{out}}$ | `output_efficiency` | Battery discharge efficiency | — |
| $\mu_e$ | `annual_standing_loss` | Battery annual self-discharge rate (default 0.24 = 2 %/month) | 1/year |
| $\overline{E}_e$ | `emax` | Battery max energy | MWh |
| $\underline{E}_e$ | `emin` | Battery min energy | MWh |
| $E_e^0$ | `eini` | Battery initial energy | MWh |
| $E_e^{\text{fin}}$ | `efin` | Battery final energy | MWh |
| $\rho_v$ | `conversion_rate` | Converter MW per battery MW, charge and discharge (a rescaling, no loss; §5.8) | — |
| $\overline{Q}_w$ | `fmax` | Waterway max flow | m³/s |
| $\underline{Q}_w$ | `fmin` | Waterway min flow | m³/s |
| $\overline{V}_r$ | `emax` | Reservoir max volume | hm³ |
| $\underline{V}_r$ | `emin` | Reservoir min volume | hm³ |
| $\kappa_u$ | `conversion_rate` (turbine) | Turbine water-to-power factor | MW/(m³/s) |
| $\overline{R}_{z,t,b}^{\text{up}}$ | `urreq` | Up-reserve requirement | MW |
| $\overline{R}_{z,t,b}^{\text{dn}}$ | `drreq` | Down-reserve requirement | MW |
| $K_g^{\text{cap}}$ | `annual_capcost` | Annual expansion cost per module | \$/year |
| $M_g$ | `expcap` | Capacity per expansion module | MW |
| $\overline{m}_g$ | `expmod` | Maximum expansion modules | — |
| $\bar{C}_g^0$ | `capacity` | Initial installed capacity | MW |
| $\phi_h$ | `pump_factor` | Pump MW consumed per m³/s lifted | MW/(m³/s) |
| $\eta_h$ | `efficiency` | Pump efficiency | — |
| $\overline{Q}_h$ | `capacity` (pump) | Pump waterway capacity | m³/s |
| $(V_k^\ell, m_k^\ell, c_k^\ell)$ | `segments` (discharge limit) | Piecewise breakpoint $k$ of reservoir discharge limit | (hm³, m³/s/hm³, m³/s) |
| $\tau_{i,t,b}$ | `target` (flow right; legacy `discharge`) | Flow-right soft target (kink point) | m³/s |
| $`f^{\min}_{i}, f^{\max}_{i}`$ | `fmin`, `fmax` (flow right) | Flow-right hard flow band | m³/s |
| $c_i^f$, $u_i$ | `fcost`, `uvalue` (flow right) | Flow-right shortfall penalty and use value | \$/(m³/s·h) |
| $c^{hf}$ | `hydro_fail_cost` | Global hydro fail cost | \$/m³ |
| $\overline{F}_o$ | `fmax` (volume right) | Volume-right per-block extraction cap | m³/s |
| $D_o$ | `demand` (volume right) | Stage demand target | m³ |
| $c_o^f$ | `fail_cost` (volume right) | Volume-right deficit penalty | \$/m³ |
| $c_o^e$ | `ecost` (volume right) | Cost of the held rights volume, charged per `ecost_mode` | \$/hm³ |
| $\alpha_o$ | `flow_conversion_rate` | Flow-to-volume conversion (= $0.0036$) | hm³/((m³/s)·h) |
| $\rho_\tau$ | `fcr` (LNG) | Flow conversion rate (tank volume) | — |
| $\lambda_\tau$ | `annual_standing_loss` (LNG) | Boil-off rate | 1/year |
| $\eta_g^{hr}$ | `heat_rate` (LNG link) | Fuel consumption per MWh (m³\_LNG/MWh); note: symbol uses η for historical reasons but this is a consumption rate, not efficiency | m³/MWh |
| $\text{SU}_g$ | `startup_cost` | Startup cost | \$ |
| $\text{SD}_g$ | `shutdown_cost` | Shutdown cost | \$ |
| $\text{NL}_g$ | `noload_cost` | No-load cost (paid while $u=1$) | \$/h |
| $R_g^{\text{up}}$ | `ramp_up` | Hourly ramp-up rate | MW/h |
| $R_g^{\text{dn}}$ | `ramp_down` | Hourly ramp-down rate | MW/h |
| $\text{SU}_g^{\text{ramp}}$ | `startup_ramp` | Ramp allowance at startup | MW |
| $\text{SD}_g^{\text{ramp}}$ | `shutdown_ramp` | Ramp allowance at shutdown | MW |
| $T_g^{\text{up}}$ | `min_up_time` | Minimum up time | h |
| $T_g^{\text{up},k}$ | `hot_min_up_time`, `warm_min_up_time`, `cold_min_up_time` | Minimum up time after a start of type $k$ | h |
| $T_g^{\text{dn}}$ | `min_down_time` | Minimum down time | h |
| $\underline{P}_g^d$ | `dispatch_pmin` | Deprecated SimpleCommitment floor (read as `Commitment.pmin`) | MW |
| $H_g$ | `inertia_constant` | Synchronous-machine inertia constant | s |
| $S_g$ | `rated_power` | Rated apparent power | MVA |
| $\Phi_p$ | `provision_factor` | Inertia conversion factor (MWs delivered per MW provided) | s |
| $\overline{R}_{z,t,b}^{H}$ | `requirement` (inertia) | Zone inertia requirement | MWs |
| $K$ | `loss_segments` | Loss pieces (per direction for `piecewise`; over $[-\overline{F},\overline{F}]$ for `tangent_signed_flow`; default 4) | — |
| $c^{th}_l$ | `loss_thermal_cost` | Price on the line-loss column (default 0.1) | \$/MWh |
| $R_l$, $V_l$ | `resistance`, `voltage` | Line resistance, nominal voltage; $c_l = R_l/V_l^2$ | Ω, kV |
| $N_e$ | `max_cycles_day` | Battery daily throughput cap (full cycles per 24 h) | 1/day |
| $`\underline{R}_p, \overline{R}_p`$ | `urmin`/`urmax` (`drmin`/`drmax`) | Reserve provision column bounds | MW |
| $\kappa^{\text{cap}}_p$ | `ur_capacity_factor` / `dr_capacity_factor` | Provision share of the installed capacity | — |
| $\eta_{c,t,b}$ | `efficiency` (CarrierConverter) | Output per unit input | — |
| $o_{c,t,b}$ | `ocost` (CarrierConverter) | Converter operating cost per unit input | \$/MWh |
| $`\overline{P}_\psi`$, $`N_\psi`$, $`a_{\psi,g}`$ | `pmax`, `n_units`, `commit_coeffs` (Plant) | Plant capacity, unit count, per-configuration unit use | MW, —, — |
| $B_o(x)$ | `bound_rule` | Right bound rule $\operatorname{clamp}(c_k + m_k x,\ \text{floor},\ \text{cap})$ | m³/s or hm³ |

### Decision Variables

| Symbol | Description | Bounds |
|--------|-------------|--------|
| $p_{g,s,t,b}$ | Generator $g$ output | $`[\underline{P}_g,\; \overline{P}_g]`$ |
| $\ell_{d,s,t,b}$ | Served load at demand $d$ | $`[0,\; \overline{L}_d]`$ |
| $q_{d,s,t,b}$ | Unserved load (curtailment) at demand $d$ | $\geq 0$ |
| $f_{l,s,t,b}^+$ | Line $l$ forward power flow ($a \to b$) | $`[0,\; \overline{F}_l^{ab}]`$ |
| $f_{l,s,t,b}^-$ | Line $l$ reverse power flow ($b \to a$) | $`[0,\; \overline{F}_l^{ba}]`$ |
| $\theta_{n,s,t,b}$ | Voltage angle at bus $n$ (Kirchhoff mode, LP units $\sigma_\theta \cdot$ rad) | $`[-\theta_{\max} \sigma_\theta,\; \theta_{\max} \sigma_\theta]`$ |
| $e_{e,s,t,b}$ | Battery $e$ energy (state of charge) | $`[\underline{E}_e,\; \overline{E}_e]`$ |
| $p_{e,s,t,b}^{\text{in}}$ | Battery $e$ charging power | $\geq 0$ |
| $p_{e,s,t,b}^{\text{out}}$ | Battery $e$ discharging power | $\geq 0$ |
| $\bar{C}_{g,t}$ | Installed capacity of generator $g$ at stage $t$ | $`[\bar{C}_g^0,\; \bar{C}_g^{\max}]`$ |
| $m_{g,t}$ | Expansion modules built at stage $t$ | $`[0,\; \overline{m}_g]`$ |
| $r_{p,s,t,b}^{\text{up}}$ | Up-reserve provision $p$ | $\geq 0$ |
| $r_{p,s,t,b}^{\text{dn}}$ | Down-reserve provision $p$ | $\geq 0$ |
| $q_z^{\text{up}}$ | Unserved up-reserve at zone $z$ | $\geq 0$ |
| $q_z^{\text{dn}}$ | Unserved down-reserve at zone $z$ | $\geq 0$ |
| $\varphi_{w,s,t,b}$ | Waterway $w$ water flow | $`[\underline{Q}_w,\; \overline{Q}_w]`$ |
| $v_{r,s,t,b}$ | Reservoir $r$ volume | $`[\underline{V}_r,\; \overline{V}_r]`$ |
| $\text{spill}_{r,s,t,b}$ | Reservoir $r$ spillway discharge | $\geq 0$ |
| $\ell_{d,s,t,b}^{\text{man}}$ | Mandatory served load at demand $d$ (min-energy) | $`[0,\; E_d^{\min}/\Delta_b]`$ |
| $\text{spill}_{g,s,t,b}$ | Generator $g$ profile curtailment | $\geq 0$ |
| $q_{d,s,t,b}^{\text{prof}}$ | Demand-profile unserved (spillover) slack | $\geq 0$ |
| $q^{\ell}_{s,t}$ | Reservoir-discharge-limit stage-average flow (`qeh`) | free |
| $\xi_{i,s,t,b}$ | FlowRight extraction flow | $`[\underline{\xi}_i,\; \overline{\xi}_i]`$ |
| $`\epsilon^{-}_{i,s,t,b}, \epsilon^{+}_{i,s,t,b}`$ | FlowRight shortfall / excess around the target | $\geq 0$ |
| $\bar{\xi}_{i,s,t}^{h}$ | FlowRight stage-average hourly flow (`qeh`) | free |
| $\xi_{o,s,t,b}^{\text{in}}$ | VolumeRight extraction rate | $`[0,\; \overline{F}_o]`$ |
| $\xi_{o,s,t,b}^{\text{sav}}$ | VolumeRight saving (deposit) rate | $\geq 0$ |
| $\nu_{o,s,t,b}$ | VolumeRight remaining rights volume (state) | $`[0,\; \overline{V}_o]`$ |
| $q_{o,s,t}^{\text{fail}}$ | VolumeRight demand deficit | $\geq 0$ |
| $e\_{\tau,s,t,b}^{\text{lng}}$ | LNG tank volume | $`[\underline{V}_\tau,\; \overline{V}_\tau]`$ |
| $d_{\tau,s,t,b}^{\text{lng}}$ | LNG delivery (inflow to tank) | $\geq 0$ |
| $u_{g,s,t,p}$ | UC binary status of generator $g$ over period $p$ | $\lbrace 0,1\rbrace$ |
| $v_{g,s,t,p}$ | UC binary startup of generator $g$ | $\lbrace 0,1\rbrace$ |
| $w_{g,s,t,p}$ | UC binary shutdown of generator $g$ | $\lbrace 0,1\rbrace$ |
| $u_{g,s,t,b}^{\text{sc}}$ | Simple-commitment binary status | $\lbrace 0,1\rbrace$ |
| $r_{p,s,t,b}^{H}$ | Inertia provision (MW dedicated for inertia) | $`[0,\; \overline{R}_p^{H}]`$ |
| $q_{z,s,t,b}^{H}$ | Inertia-zone requirement slack | $`[0,\; \overline{R}_{z,t,b}^{H}]`$ |
| $f_{l,k,s,t,b}^{\pm}$ | Line $l$ flow on loss segment $k$ (direction $\pm$, `piecewise` / `bidirectional`) | $`[0,\; w_{l,k}]`$ |
| $`\ell_{l,s,t,b}`$, $`\ell^{\pm}_{l,s,t,b}`$ | Line loss (shared, or per direction) | $`[0,\; c_l \overline{F}_l^2]`$ |
| $x_{c,s,t,b}$ | Carrier-converter input | $`[0,\; \overline{X}_c]`$ |
| $`e_{k,s,t,b}`$, $`d^{\text{in}}_{k,s,t,b}`$, $`d^{\text{out}}_{k,s,t,b}`$ | Carrier-storage energy, charge, discharge | as §5.7 |
| $x_{i,s,t,b}$ | User decision variable (`DecisionVariable`, per its scope) | $`[\underline{x}_i,\; \overline{x}_i]`$ |
| $z_{k,s,t,b}$ ($z^{\pm}$) | Soft user-constraint slack | $\geq 0$ |

> **Note on line flows**: When `use_line_losses` is enabled and
> $\lambda_l > 0$, the solver creates separate forward ($f^+$) and reverse
> ($f^-$) flow variables. When $\lambda_l = 0$, a single bidirectional
> variable $`f_l \in [-\overline{F}_l^{ba},\; \overline{F}_l^{ab}]`$ is used.

---

## 3. Compact Formulation

The following compact formulation follows the standard GTEP LP structure
[[1]](#ref1) [[3]](#ref3) [[10]](#ref10), extended with the FESOP
enhancements for renewable integration and storage [[4]](#ref4):

```math
\min_{p, \ell, q, f, \theta, e, \bar{C}, m, \ldots}
\quad
\underbrace{
\sum_{s \in \mathcal{S}} \sum_{t \in \mathcal{T}} \sum_{b \in \mathcal{B}_t}
\omega_{s,t,b}
\left[
  \sum_{g} c_g \, p_{g,s,t,b} +
  \sum_{d} c_d^{\text{fail}} q_{d,s,t,b} +
  \sum_{l} c_l \left( f_{l,s,t,b}^+ + f_{l,s,t,b}^- \right)
\right]
}_{\text{OPEX}}
\;+\;
\underbrace{
\sum_{g} \sum_{t} \omega_t^{\text{cap}} \, K_g^{\text{cap}} \, m_{g,t}
}_{\text{CAPEX}}
```

where the combined weighting factor is:

```math
\omega_{s,t,b} \;=\; \frac{\pi_s \cdot \delta_t \cdot \Delta_b}{\sigma}
```

subject to the constraint families below.  The numbering C1–C61 is the
one of the white paper's constraint summary (`docs/white_paper/sections/
formulation.tex`); C62 onwards are the families documented here and
appended in the same order.

| # | Constraint | Section | $\forall$ |
|---|-----------|---------|-----------|
| (C1) | Bus power balance | §5.1 | $n, s, t, b$ |
| (C2) | Demand balance | §5.4 | $d, s, t, b$ |
| (C3) | Kirchhoff voltage law | §5.6 | $l, s, t, b$ |
| (C4) | Generator output bounds | §5.2 | $g, s, t, b$ |
| (C5) | Capacity expansion | §5.11 | $g, t$ |
| (C6) | Generator profile | §5.3 | $g, s, t, b$ |
| (C7) | Demand minimum energy (`served`: per period; `lman`: per stage) | §5.4 | $d, s, t$ |
| (C8) | Line capacity | §5.5 | $l, s, t, b$ |
| (C9) | Battery state of charge | §5.7 | $e, s, t, b$ |
| (C10) | Converter coupling | §5.8 | $v, s, t, b$ |
| (C11) | Reserve requirements | §5.9 | $z, s, t, b$ |
| (C12) | Reserve–generator coupling | §5.9 | $p, s, t, b$ |
| (C13) | Hydro water balance | §5.10 | $j, s, t, b$ |
| (C14) | Turbine conversion | §5.10 | $u, s, t, b$ |
| (C15) | Transformer / phase shifter | §5.6 | $l, s, t, b$ |
| (C16) | Flow-right averaging | §5.13 | $i, s, t$ |
| (C17) | Volume-right balance | §5.13 | $o, s, t, b$ |
| (C18) | User-defined constraint | §5.12 | user-defined |
| (C19) | Pump power–flow coupling | §5.10 bis | $h, s, t, b$ |
| (C20) | LNG tank volume balance | §5.14 | $\tau, s, t, b$ |
| (C21) | Unit-commitment logic (3-bin) | §5.15 | $g, s, t, p$ |
| (C22) | UC generation bounds | §5.15 | $g, s, t, b$ |
| (C23)–(C25) | Block commitment status / upper / lower | §5.16 | $g, s, t, b$ |
| (C26) | Inertia-zone requirement | §5.17 | $z, s, t, b$ |
| (C27) | Inertia-provision coupling | §5.17 | $p, s, t, b$ |
| (C28) | Loss tangents (signed flow) | §5.5 | $l, s, t, b, k$ |
| (C29) | Emission cap | §5.14 bis | $z, s, t$ |
| (C30)–(C39) | Gas network (balance, supply volume, Weymouth, line pack, compressor, plant gate, linearised Weymouth, SLP proximal, compressor motor) | §5.19 | see §5.19 |
| (C40) | LNG soft floor / final target | §5.14 | $\tau, s, t$ |
| (C41) | Fuel offtake cap / take-or-pay floor | §5.14 | $f, s, t$ |
| (C42) | Battery mode floors | §5.8 | $e, s, t, b$ |
| (C43) | Charge / discharge exclusivity | §5.7 | $e, s, t, b$ |
| (C44) | Dynamic reserve planes | §5.9 | $z, b, k$ |
| (C45) | BESS reserve deliverability | §5.9 | $e, s, t, b$ |
| (C46) | Inertia commitment credits | §5.17 | $z, j, s, t, b$ |
| (C47)–(C48) | Point-stage storage (collocation / banded) | §5.7 | $e, s, t, b$ |
| (C49) | Thermal limit with losses | §5.5 | $l, s, t, b$ |
| (C50)–(C51) | Power-based UC (boundary power, capacity and ramp) | §5.15 bis | $g, s, t, b$ |
| (C52) | Risk-averse tail (CVaR) | §4.5 | $s$ |
| (C53) | Candidate-line KVL disjunction | §5.6 | $l, s, t, b$ |
| (C54)–(C58) | LinDistFlow (reactive balance, voltage drop, MVA polygon, candidate feeder, radiality) | §5.6 bis | see §5.6 bis |
| (C59) | Seepage envelope | §5.10 | $i, s, t, b, k$ |
| (C60) | Cumulative emission window | §5.14 bis | $z, s, t$ |
| (C61) | Reserve-market bidder priority | §5.9 bis | $s, h$ |
| (C62) | Loss segment link (`piecewise` / `bidirectional`) | §5.5 | $l, s, t, b$ |
| (C63) | Loss secant / centered rows (`tangent_signed_flow`) | §5.5 | $l, s, t, b, j$ |
| (C64) | UC ramp-up / ramp-down | §5.15 | $g, s, t, b$ |
| (C65) | UC minimum up / down time | §5.15 | $g, s, t, p$ |
| (C66) | Line switching gate (OTS) | §5.6 | $l, s, t, b$ |
| (C67) | Dynamic line rating | §5.5 | $l, s, t, b$ |
| (C68) | Battery power envelope | §5.7 | $e, s, t, b$ |
| (C69) | Storage daily cycle limit | §5.7 | $e, s, t, k$ |
| (C70) | Reserve provision capacity share | §5.9 | $p, s, t, b$ |
| (C71) | Reactive / fault-level reserve | §5.9 | $z, s, t, b$ |
| (C72) | Reserve-market minimum award | §5.9 bis | $i, s, h$ |
| (C73) | Flow-right demand coupling | §5.13 | $i, s, t, b$ |
| (C74) | Volume-right stage demand | §5.13 | $o, s, t$ |
| (C75) | User-constraint span rows (day / stage / phase / global) | §5.12 | per scope |
| (C76) | Carrier node balance | §5.18 | $n, s, t, b$ |
| (C77) | Carrier-converter capacity | §5.18 | $c, s, t, b$ |
| (C78) | Carrier-demand stage energy | §5.18 | $h, s, t$ |
| (C79) | Plant capacity | §5.20 | $\psi, s, t, b$ |
| (C80) | Plant unit count / configuration mutex | §5.20 | $\psi, s, t, b$ |
| (C81) | Preventive branch N-1 / N-k (LODF, lazy) | §5.6 quater | $c, m, s, t, b$ |
| (C81a) | Battery charge capped by a co-located plant (`charge_source`) | §5.7 | $e, s, t, b$ |
| (C81b) | Plant ramp-up / ramp-down on the member sum | §5.20 | $\psi, s, t, b$ |
| (C81c) | Flowgate: joint limits on several line flows | §5.6 quinquies | $k, s, t, b$ |

---

## 4. Objective Function

The objective minimizes the total expected discounted system cost.

### 4.1 Cost Weighting

Every operational cost coefficient is multiplied by the universal weighting
factor:

$$
\omega_{s,t,b} = \frac{\pi_s \cdot \delta_t \cdot \Delta_b}{\sigma}
$$

| Factor | Formula | Description |
|--------|---------|-------------|
| $\pi_s$ | `scenario.probability_factor` | Scenario probability (sum to 1) |
| $\delta_t$ | $(1 + r)^{-\tau_t / 8760}$ | Continuous discounting from stage start time $\tau_t$ (hours) |
| $\Delta_b$ | `block.duration` | Block duration in hours |
| $\sigma$ | `scale_objective` (default 1000) | Numerical scaling divisor |

The discount factor uses continuous compounding based on the stage start
time $\tau_t$ measured in hours from the planning horizon origin:

$$
\delta_t = (1 + r)^{-\tau_t / 8760} \cdot \delta_t^{\text{user}}
$$

where $\delta_t^{\text{user}}$ is an optional user-supplied per-stage
discount factor (default 1.0).

### 4.2 Operational Costs (OPEX)

```math
z_{\text{OPEX}} = \sum_{s \in \mathcal{S}} \sum_{t \in \mathcal{T}}
\sum_{b \in \mathcal{B}_t} \omega_{s,t,b}
\Bigg[
  \underbrace{\sum_{g \in \mathcal{G}} c_{g,s,t,b} \; p_{g,s,t,b}}_{\text{Generation cost}} +
  \underbrace{\sum_{d \in \mathcal{D}} c_{d,t}^{\text{fail}} \; q_{d,s,t,b}}_{\text{Curtailment cost}} +
  \underbrace{\sum_{l \in \mathcal{L}} c_{l,t} \left( f_{l,s,t,b}^{+} + f_{l,s,t,b}^{-} \right)}_{\text{Transfer cost}}
\Bigg]
```

Additional OPEX terms may include:

<!-- markdownlint-disable MD013 -->
- **Reserve failure cost**:
  $\sum_{z} c_z^{\text{rfail}} (q_{z,s,t,b}^{\text{up}} + q_{z,s,t,b}^{\text{dn}})$
- **Reserve provision cost**:
  $`\sum_{p} \bigl( c_{p,t}^{\text{ur}} \; r_{p,s,t,b}^{\text{up}} + c_{p,t}^{\text{dr}} \; r_{p,s,t,b}^{\text{dn}} \bigr)`$
- **Spillway cost**: $`\sum_{r} c_{r,t}^{\text{spill}} \; \text{spill}_{r,s,t,b}`$
- **Junction drain cost**: $`\sum_{j} c_{j}^{\text{drain}} \; \delta_{j,s,t,b}`$
  (§5.10)
- **Spill O&M cost** (default on, `spill_om_cost`):
  $`\sum_{r} 0.0036 \, c_r^{\text{om}} \bigl( \text{spill}_{r,s,t,b} + \delta_{j(r),s,t,b} + \sum_{w \in \mathcal{W}_r^{\text{spill}}} Q_{w,s,t,b} \bigr)`$,
  with $c_r^{\text{om}}$ [\$/hm³] the reservoir's `spill_om_cost`, else
  $`\min\bigl(c^{\text{om}}, 0.01 \, E_r / 0.0036\bigr)`$ for the global
  $c^{\text{om}}$ (default 1 \$/hm³; no cap when $E_r = 0$), $E_r$ the
  downstream chain [MW/(m³/s)] ($\sum$ downstream production factors, or
  explicit `energy_equivalent_factor` $\times \alpha_r$); 0.0036 is the
  physical hm³ per (m³/s)·h, independent of the volume unit $\alpha_r$
  (`flow_conversion_rate`); $j(r)$ the reservoir's junction (only when it
  drains) and $\mathcal{W}_r^{\text{spill}}$ the spill waterways
  (`_ver`, `Vert_`, `type = "spill"`) leaving $j(r)$.  Added on top of
  $c^{\text{spill}}$, $c^{\text{drain}}$ and $c_w$; its energy
  equivalent is at most 0.01 \$/MWh.  Breaks spill-degenerate SDDP
  faces.  <!-- source: source/spill_om_cost.cpp -->
- **Emission price and CCS cost**:
  $`\sum_{\nu} c^{\text{em}}_{z(\nu),t} \, (\alpha^{\text{em}}_{\nu,t,b} / \Delta_b) \, p_{g(\nu),s,t,b}`$
  plus capture cost (§5.14 bis); soft emission-cap slack
  $`c^{\text{cap}}_{z,t} \, s^{\text{cap}}_{z,s,t}`$ is weighted by
  $\pi_s \delta_t / \sigma$ only
- **Generator profile spillover cost**: $`\sum_{g} c_{g,t}^{\text{spill}} \; \text{spill}_{g,s,t,b}`$

<!-- markdownlint-enable MD013 -->

### 4.3 Investment Costs (CAPEX)

```math
z_{\text{CAPEX}} = \sum_{g} \sum_{t \in \mathcal{T}}
\omega_t^{\text{cap}} \; K_g^{\text{cap}} \; m_{g,t}
```

where the investment cost weight is:

$$
\omega_t^{\text{cap}} = \frac{\delta_t \cdot T_t}{\sigma}
$$

with $T_t$ the stage duration in hours and the annualized cost converted to
an hourly rate:

$$
K_g^{\text{hour}} = \frac{K_g^{\text{cap}}}{8760}
$$

The same expansion structure applies to demands, lines, batteries, and
converters. The CAPEX term generalizes to all expandable components.

**Annuity from an overnight cost (per-candidate private rate).** A
generator, line, battery (energy and power axes) or converter may give
its investment as an overnight cost $I_g$ (`overnight_capcost`, \$ per
unit of capacity), an economic life $n_g$ (`economic_life`, years) and
its own private rate $\rho_g$ (`wacc`) instead of `annual_capcost`.
Where `annual_capcost` is unset the LP uses

$$
K_g^{\text{cap}} = I_g \cdot \mathrm{CRF}(\rho_g, n_g),
\qquad
\mathrm{CRF}(\rho, n) = \frac{\rho (1 + \rho)^n}{(1 + \rho)^n - 1}
$$

with $\rho_g = r$ (the social `annual_discount_rate`) when `wacc` is
unset, $\mathrm{CRF} = 1/n$ at $\rho = 0$ and $\mathrm{CRF} = \rho$
(perpetuity) when $n_g$ is unset.  The stage discount factor
$\delta_t$ keeps the social rate $r$: present values are social, the
annuity is the investor's.  Each candidate carries its own $\rho_g$, so
alternative candidates for one site (many small modules at one rate,
one large lumpy module at another) compete on their own financing
cost.  All three fields unset (default) leave the LP unchanged.  See
[investment economics](../methods/investment-economics.md).

**Fixed O&M of expansion capacity.**  Every expandable element (and the
battery power axis, `power_fixed_om_cost`, forwarded to its converter)
may give a fixed O&M cost $F_g$ (`fixed_om_cost`, \$ per unit of
capacity and year, a stage schedule).  It is a yearly cost of each unit
built, charged with the annuity and with the same stage discounting:

$$
K_g^{\text{cap}} \leftarrow K_g^{\text{cap}} + F_g ,
$$

so the capacity-cost row accumulates $(K_g + F_g)/8760$ per MW-hour
built from that stage on.  An absolute \$/MW-year value is used (not a
fraction of the overnight cost) because published cost data quote fixed
O&M that way and because it then applies equally to `annual_capcost`
and `overnight_capcost` candidates.  Unset (default) leaves the LP
bit-identical.

### 4.4 Complete Objective

$$
\min \quad z = z_{\text{OPEX}} + z_{\text{CAPEX}}
$$

### 4.5 Risk-Averse Objective: the Social CVaR (opt-in)

`model_options.risk_measure = "cvar"` replaces the expectation over the
scenarios of a (scene, phase) LP by the mean-CVaR blend of Rockafellar
and Uryasev [R1].  It is the **social CVaR**: the risk measure of the
planner or regulator, applied to the *system* cost, with the tail ranked
by system cost or by an exogenous supply-risk index.  It is not the risk
of a private investor (the profit of one project), which is measured
ex post, project by project — see
[investment economics §7.4](../methods/investment-economics.md#74-risk-averse-planner-cvar-instead-of-a-wacc-premium).  Write the objective of the default LP as

```math
z = F + \sum_{s} \pi_s O_s ,
```

with $F$ the scenario-independent (first-stage) part — the capacity
annuities $`z_{\text{CAPEX}}`$ (`capacost` columns) and any column built
outside the per-scenario loop — and $`O_s`$ the discounted operating cost of
scenario $s$ *conditional on* $s$ (every OPEX coefficient divided by
$`\pi_s`$, plus the scenario's share of the objective constant, e.g. the
demand-failure baseline).  With weight $\lambda \in [0,1]$
(`cvar_weight`, default 0.5) and tail level $\alpha \in [0,1)$
(`cvar_alpha`, default 0.95) the LP solves

```math
\min\ F + (1-\lambda) \sum_s \pi_s O_s
 + \lambda \Big( P\,\eta + \frac{1}{1-\alpha} \sum_s \pi_s u_s \Big)
```

```math
u_s + \eta - O_s \ \ge\ 0 \quad (\mu_s), \qquad u_s \ge 0, \qquad \eta \text{ free},
```

$`P = \sum_s \pi_s`$ (1 for the single scene of a monolithic run).  At the
optimum $\eta$ is the value-at-risk $`\mathrm{VaR}_\alpha`$ and
$`\eta + \frac{1}{(1-\alpha)P}\sum_s \pi_s u_s = \mathrm{CVaR}_\alpha(O)`$,
the mean of the worst $(1-\alpha)$ share of the scenario costs.

**Why investment is not in the rows.**  $F$ is the same in every
scenario, and CVaR is translation-equivariant:
$\mathrm{CVaR}(F + O) = F + \mathrm{CVaR}(O)$.  So the capacity columns
keep their coefficients and only the operating costs are risk-adjusted;
the result is identical to putting the full scenario cost $`F + O_s`$ in
the rows.  Scenario-dependent objective constants are not translation
invariants and are moved into the row right-hand side.

**Build.**  The construct is appended after the element build loop
(`source/risk_measure_lp.cpp`): the per-(scenario, stage) build calls
are tracked as column ranges; each costed column $j$ of scenario $s$
gets the row coefficient $`-c_j/\pi_s`$ and its objective coefficient is
scaled by $1-\lambda$; the capacity columns (`capainst`, `capacost`,
`expmod`) are excluded; columns with a face-value (`raw`) cost are left
risk-neutral with a warning.  $\eta$ and $`u_s`$ carry column and row
scale `scale_objective`.  It adds $1 + |\mathcal{S}|$ columns and
$|\mathcal{S}|$ rows.  `risk_measure = "expected"` (default) builds
nothing: the LP is byte-identical.

**Duals: risk-adjusted probabilities.**  Stationarity in $\eta$ and $`u_s`$
gives

```math
\sum_s \mu_s = \lambda P, \qquad 0 \le \mu_s \le \frac{\lambda\,\pi_s}{1-\alpha},
```

so $`\tilde\pi_s = (1-\lambda)\pi_s + \mu_s`$ is a probability measure on
the scenarios ($`\sum_s \tilde\pi_s = P`$) that puts extra weight on the
costly ones: the risk envelope of CVaR [R2].  Every per-scenario dual
gtopt reports is unfolded by $`\pi_s \delta_t \Delta_b`$ (§6.1), so it
equals $`\zeta_s = \tilde\pi_s / \pi_s`$ times the scenario's own marginal
value; e.g. the bus price written for scenario $s$ is
$`\hat\lambda_{s,b} = \zeta_s\, m_{s,b}`$.  The zero-profit identity of an
interior built project (complementary slackness on its capacity column)
reads

```math
\sum_s \tilde\pi_s \sum_{t,b} \delta_t \Delta_b\,(m_{s,b} - c)\,q_{s,b}
 = \text{annuity} ,
```

i.e. it holds under $\tilde\pi$, not under $\pi$.  The difference
annuity $`-\ \mathbb{E}_\pi[\text{margin}]`$ is the risk premium the
risk-averse planner pays the project.  `risk_measure.csv` (next to
`solution.csv`) lists per (scene, phase, scenario) $`\pi_s`$, $`O_s`$,
$\eta$, $`u_s`$, $`\mu_s`$, $`\tilde\pi_s`$, $`\zeta_s`$, $\alpha$, $\lambda$;
`gtopt_cost_recovery` divides the duals by $`\zeta_s`$ and weights the
scenarios by $`\tilde\pi_s`$.

**Tail ranking (`risk_rank_by`, `risk_tail`) and trimming
(`risk_measure = "trim"`).**  The rows above rank the scenarios by their
own cost at the optimum (`risk_rank_by = "cost"`): the tail is
endogenous.  Only the *upper* cost tail with CVaR weighting is convex;
trimming the costliest scenarios or weighting up the cheapest would
reward cost, so validation rejects those combinations.  A regulator
often defines the supply-risk tail exogenously instead, e.g. the driest
hydrologies, or the scenarios of highest expected unserved energy.
`risk_rank_by = "index"` ranks the scenarios by `Scenario.risk_index`;
`risk_tail = "upper" | "lower"` picks the side.  With $`t_s`$ the share of
scenario $s$ in the first $(1-\alpha)P$ of probability mass along that
ranking (the boundary scenario split), the risk-adjusted probabilities
are fixed:

```math
\tilde\pi_s = (1-\lambda)\pi_s + \lambda \frac{t_s}{1-\alpha}
\quad (\texttt{cvar}), \qquad
\tilde\pi_s = (1-\lambda)\pi_s + \lambda \frac{\pi_s - t_s}{\alpha}
\quad (\texttt{trim}),
```

both summing to $P$.  The LP needs no row: every OPEX coefficient and
objective constant of scenario $s$ is multiplied by
$`\tilde\pi_s/\pi_s`$ (`apply_tail_weights_to_lp`).  The duals carry the
same factor $`\zeta_s`$, and `risk_measure.csv` reports $`\tilde\pi_s`$
(with $`\eta = u_s = 0`$).  `cvar` weights the tail up (supply security:
plan for the dry years); `trim` removes it (e.g. exclude a few extreme
wet years that would distort the plan).

**Special cases.**  $\lambda = 0$: expected cost (rows slack, $\mu = 0$).
$\alpha = 0$: $`\mathrm{CVaR}_0 = \mathbb{E}`$ ($`\mu_s = \lambda\pi_s`$).
$\alpha \to 1$: the worst scenario.  $\lambda = 1$: scenarios outside
the tail get $`\tilde\pi_s = 0`$ — their dispatch is unpriced and not
unique, which is why the default is $\lambda = 0.5$.

**Scope.**  Monolithic, single-phase only; validation rejects
`method = sddp | cascade` and more than one phase.  With several scenes
each scene LP is risk-averse over its own scenarios (conditional
probabilities $`\pi_s / P`$).  Integer expansion (MIP) is supported; the
duals come from the pricing LP (`pricing_mode`), which keeps the rows.
Use the risk measure **instead of** a risk premium in the candidates'
`wacc`, never on top of one (risk counted twice; see
[investment economics §7.4](../methods/investment-economics.md#74-risk-averse-planner-cvar-instead-of-a-wacc-premium)).

**SDDP and cascade: nested mean-CVaR (experimental, 1.5.0).**  The
end-of-horizon CVaR above couples all scenarios through $\eta$ and is
not decomposable by (scene, phase).  Under `method = "sddp"` /
`"cascade"` the same option selects the *nested* (time-consistent)
mean-CVaR of Shapiro [R3] and Philpott–de Matos [R4] instead: the
cost-to-go of a backward cell is the conditional risk measure of its
children, gtopt's backward-pass apertures $a$ with probabilities
$`p_a`$ normalised over the cell,

```math
\mathcal{Q}_t(x) = \rho\bigl(Q_{t+1,a}(x)\bigr),\qquad
\rho(Z) = (1-\lambda)\sum_a p_a Z_a + \lambda\,\mathrm{CVaR}_\alpha(Z)
        = \max_{w\in\mathcal{W}} \sum_a w_a Z_a,
```

```math
\mathcal{W} = \Bigl\{(1-\lambda)p + \lambda q \;:\;
0 \le q_a \le \tfrac{p_a}{1-\alpha},\ \textstyle\sum_a q_a = 1\Bigr\}.
```

Every per-cell LP keeps its expected-cost objective; only the weights
of the cell's aperture cuts change.  At the trial state $`\hat x`$, with
aperture cuts $`c_a(x) = Q_a(\hat x) + g_a^\top(x-\hat x)`$, the cell's
cut is $`\alpha_t \ge \sum_a w_a\,c_a(x)`$ with $w$ the maximiser at
$`\hat x`$: $q$ puts $`p_a/(1-\alpha)`$ on the apertures with the largest
$`Q_a(\hat x)`$ until a mass of 1 is reached, the boundary aperture split
and ties broken by the aperture's position in the cell
(`nested_cvar_aperture_cut`, `include/gtopt/sddp_nested_cvar.hpp`).

*Validity.*  $w \ge 0$ and $`c_a \le Q_a`$, so for every $x$

```math
\sum_a w_a c_a(x) \le \sum_a w_a Q_a(x)
\le \max_{w'\in\mathcal{W}} \sum_a w'_a Q_a(x) = \rho(Q(x)):
```

the cut never exceeds the risk-adjusted cost-to-go, and it is tight at $`\hat x`$ when every $`c_a`$
is ($w$ attains the max there).  By induction over the stages (each
aperture LP prices its own future with cuts of the same kind, and
$\rho$ is monotone) the first-phase value is a lower bound of the nested
objective.  $\lambda = 0$ gives $w = p$, the risk-neutral cut.  Any
expected cut is also valid for $\rho$ because $\mathbb{E} \le \rho$
($`\mathrm{CVaR}_\alpha \ge \mathbb{E}`$); cells whose apertures did not
all solve (feasibility cuts, the `aperture_drop_weighting` floor,
`aperture_failure_value` transfers) therefore keep their risk-neutral
cut — valid, only looser.  Feasibility cuts cut infeasible states and
do not depend on the measure.  Aperture modes whose per-aperture cut is
not tight at $`\hat x`$ (`reduced_cost`, `dual_shared`, `screened`) rank
the apertures by the cut values instead of $`Q_a(\hat x)`$: still valid
(the inequality holds for every $w\in\mathcal{W}$), possibly looser.

*Scenes.*  The measure applies over the apertures of each backward cell
(scene, phase).  The scenes themselves keep their probability weights:
the lower bound is $`\sum_s p_s`$ (first-phase value of scene $s$), and
under `cut_sharing = multicut` / `markov` the objective's
$`\sum_r w_r\varphi_r`$ stays an expectation over the source scenes, each
$`\varphi_r`$ bounded by scene $r$'s risk-adjusted cuts (the composite
$`\mathbb{E}_{\text{scene}}\circ\rho_{\text{apertures}}`$; fixed
risk-adjusted weights in that row would not be valid, since the
maximiser moves with the state).  `one_phi` / `exchangeable` copy a cut
only between scenes with the same future, whose risk-adjusted
cost-to-go is the same function (scaled by $`p_{dest}/p_{src}`$, which
$\rho$'s positive homogeneity preserves).

*Bounds.*  The lower bound is the risk-adjusted value; the forward pass
still simulates the policy's *expected* cost, which is not an upper
bound of the nested objective (it may lie below the LB).  The gap is
therefore no stopping rule: the run stops on lower-bound stationarity
(`stationary_tol` over `stationary_window`) or at `max_iterations`
([SDDP §4.17](../methods/sddp.md#417-risk-averse-sddp-nested-mean-cvar)).
Investment in SDDP is first-stage: nested CVaR changes it only through
the risk-adjusted cost-to-go of the first stage.  An inner
approximation that would give a true upper bound (Philpott, de Matos
and Finardi [R5]) is not implemented.

[R1] R. T. Rockafellar and S. Uryasev, "Optimization of conditional
value-at-risk," *J. Risk* 2(3), 21–41, 2000.
[R2] P. Artzner, F. Delbaen, J.-M. Eber and D. Heath, "Coherent measures
of risk," *Math. Finance* 9(3), 203–228, 1999.
[R3] A. Shapiro, "Analysis of stochastic dual dynamic programming
method," *Eur. J. Oper. Res.* 209(1), 63–72, 2011.
[R4] A. B. Philpott and V. L. de Matos, "Dynamic sampling algorithms for
multi-stage stochastic programs with risk aversion," *Eur. J. Oper. Res.*
218(2), 470–483, 2012.
[R5] A. Philpott, V. de Matos and E. Finardi, "On solving multistage
stochastic programs with coherent risk measures," *Oper. Res.* 61(4),
957–970, 2013.

---

## 5. Constraints by Component

### 5.1 Bus Power Balance

The power balance at each bus $n$ ensures that total injection equals total
withdrawal (Kirchhoff's Current Law) [[11]](#ref11):

```math
\sum_{g \in \mathcal{G}_n} (1 - \lambda_g) \; p_{g,s,t,b}
\;-\; \sum_{d \in \mathcal{D}_n} (1 + \lambda_d) \; \ell_{d,s,t,b}
\;+\; \sum_{l \in \mathcal{L}_n^+} f_{l,s,t,b}^{\text{net,in}}
\;-\; \sum_{l \in \mathcal{L}_n^-} f_{l,s,t,b}^{\text{net,out}}
\;=\; 0
\qquad \forall \; n, s, t, b
```

where:
- $(1 - \lambda_g)$ accounts for generator injection losses
- $(1 + \lambda_d)$ accounts for demand-side losses (load + losses must be served)
- The line flow contributions depend on loss modeling (see
  [Section 5.5](#55-transmission-line-constraints))

The **dual variable** of this constraint is the **Locational Marginal Price
(LMP)** at bus $n$, reported as `balance_dual` in the output.

### 5.2 Generator Constraints

#### Output Bounds

```math
\underline{P}_{g,t,b} \;\leq\; p_{g,s,t,b} \;\leq\; \overline{P}_{g,t,b}
\qquad \forall \; g, s, t, b
```

The effective bounds at each block depend on stage-specific and
block-specific parameters:

```math
\overline{P}_{g,t,b} = \min\bigl(\overline{P}_{g,t}(b),\; \bar{C}_{g,t}\bigr)
\qquad
\underline{P}_{g,t,b} = \max\bigl(\underline{P}_{g,t}(b),\; 0\bigr)
```

where $\overline{P}\_{g,t}(b)$ and $\underline{P}\_{g,t}(b)$ are the
block-level schedule values of `pmax` and `pmin` respectively, and
$\bar{C}\_{g,t}$ is the installed capacity at stage $t$.

#### Cost Coefficient

The LP column cost for $p_{g,s,t,b}$ is:

$$
\text{cost}(p_{g,s,t,b}) = c_{g,s,t,b} \cdot \omega_{s,t,b}
= \frac{c_{g,s,t,b} \cdot \pi_s \cdot \delta_t \cdot \Delta_b}{\sigma}
$$

The variable cost $c_{g,s,t,b}$ (`gcost`) is indexed by scenario, stage
and block.  A scalar, a `[stage][block]` array, or a long file without a
`scenario` column gives $c_{g,s,t,b} = c_{g,t,b}$ for every scenario: the
LP is the same as before scenario indexing existed.  A
`[scenario][stage][block]` array, or a file with a `scenario` column,
sets one cost per scenario, e.g. a scenario fuel price.  The probability
$\pi_s$ stays in $\omega_{s,t,b}$, so the expected generation cost is
$`\sum_s \pi_s \sum_{t,b} \delta_t \Delta_b\, c_{g,s,t,b}\, p_{g,s,t,b} / \sigma`$.
The scenarios share the first-stage decisions (investment columns) of
their scene; with one scene per scenario (SDDP / cascade), each scene LP
reads only its own scenario's cost.  The cost enters only the objective;
output duals are divided by the same weight $\omega_{s,t,b}$, so the LMP
of scenario $s$ is in \$/MWh of that scenario.  With a fuel, the slope is
$`P_{f,t,b}\, h_g + c_{g,s,t,b}`$ (`fuel.price` × `heat_rate` + `gcost`).

#### Capacity Linking

When capacity expansion is enabled for generator $g$:

```math
p_{g,s,t,b} \;\leq\; \bar{C}_{g,t}
\qquad \forall \; s, t, b
```

This constraint links the operational variable to the investment variable
(see [Section 5.11](#511-capacity-expansion-constraints)).

#### Maintenance Outage (`outage_fraction`)

With a maintenance schedule $f_{g,t,b} \in [0, 1]$ (`Generator.outage_fraction`,
unset = 0) only the available fraction $a_{g,t,b} = 1 - f_{g,t,b}$ of the unit
can run:

```math
a_{g,t,b}\,\underline{P}_{g,t,b} \;\leq\; p_{g,s,t,b} \;\leq\; a_{g,t,b}\,\overline{P}_{g,t,b},
\qquad
p_{g,s,t,b} \;\leq\; a_{g,t,b}\,\bar{C}_{g,t}
```

For a monthly block, $f = d/D$ ($d$ days out of $D$) reproduces PLP's
average derate $\overline{P}(1 - d/D)$ while keeping maintenance apart from
derates and entry / retirement.  The reserve headroom rows
(§5.9) are built from these scaled bounds, so
$`p + \sum r^{\uparrow} \le a\,\overline{P}`$ (or $`\le a\,\bar{C}`$) in every mode;
`model_options.outage_reserve_mode` only changes the provision ceiling:
`none` keeps $\overline{r}$, `proportional` uses $`a\,\overline{r}`$ (the unit
offers reserve only for the share of the block it is in service), `exclude`
sets $\overline{r} = 0$ (and clamps a floor $\underline{r}$ to it) whenever
$f > 0$.

### 5.3 Generator Profile Constraints

When a generator profile $\phi_g(s,t,b)$ is defined (e.g., for solar or
wind plants), the profile bounds the output at each block.  The profile is
a **per-unit factor of the capacity** $\bar{C}_{g,t}$, not MW.  The
available energy is capped by the generation range, so curtailment can
never exceed what the unit could physically produce:

```math
A_{g,s,t,b} = \min\!\left(\phi_g(s,t,b)\,\bar{C}_{g,t},\; \bar{P}_{g,t,b}\right)
```

where $\bar{P}_{g,t,b}$ is the upper bound of the generation column (block
`pmax`, already capped by a fixed capacity).

**Slack-free form** (default: no spillover cost, $c_g^{\text{spill}} = 0$).
No spillover column is created; the profile row is an inequality:

```math
p_{g,s,t,b} \;\le\; A_{g,s,t,b} \qquad \forall \; s, t, b
```

With an expansion (capacity) column the row reads
$`p_{g,s,t,b} - \min(\phi_g, 1)\,C_{g,t} \le 0`$: a profile above 1 is clipped
(with a warning) so the unit never produces more than its built capacity.

Curtailment is reconstructed after the solve,
$`\text{spill}_{g,s,t,b} = \max(0,\, A_{g,s,t,b} - p_{g,s,t,b})`$ (with a
capacity column $`A = \min(\min(\phi_g,1)\,C^\star_{g,t}, \bar{P}_{g,t,b})`$),
and written to `GeneratorProfile/spillover_sol`.  `spillover_dual` is the
dual of the $\le$ row (same sign convention as the equality row it
replaces: $\partial z / \partial A \le 0$), and `spillover_cost` is the
reduced cost the zero-cost slack would have had, $-\text{dual}$.

**Slack form** (when $c_g^{\text{spill}} \neq 0$ in the stage).  The priced
spillover keeps its column:

$$
p_{g,s,t,b} + \text{spill}_{g,s,t,b} = A_{g,s,t,b},
\qquad 0 \le \text{spill}_{g,s,t,b} \le A_{g,s,t,b}
$$

(with a capacity column:
$`p + \text{spill} - \min(\phi_g,1)\,C_{g,t} = 0`$,
$`\text{spill} \le \min(\phi_g,1)\,\bar{C}^{\max}_{g,t}`$), costed at
$c_g^{\text{spill}} \cdot \omega\_{s,t,b}$.

> **Why slack-free.** The spillover column is a column singleton in an
> equality row; every presolve turns `p + s = A, s ≥ 0` into `p ≤ A`.  The
> slack-free form builds that reduced LP directly: one column fewer per
> profiled generator × block, identical optimum and identical row dual.
> A priced spillover (`scost ≠ 0`) would need the substitution
> `cost(spill) = c·A − c·p` folded into the generation cost; the column is
> kept in that (rare) case instead.
> <!-- source: include/gtopt/profile_object_lp.hpp (add_profile_to_lp) -->

**Row as a column bound** (`model_options.lp_reduction`, monolithic method).
With a fixed capacity the slack-free row has a single variable.  Under
`lp_reduction` it is not added: the upper bound of the generation column
becomes $`\min(\bar{P}_{g,t,b}, A_{g,s,t,b})`$, with the same feasible set
and optimum.  With $`r`$ the reduced cost of the column in the reduced LP,
the dual $`y`$ of the row and the reduced cost $`r_p`$ of the column in the
LP with the row are recovered as

```math
(y,\, r_p) =
\begin{cases}
(\min(r, 0),\; \max(r, 0)) & A_{g,s,t,b} < \bar{P}_{g,t,b}
  \text{ and } p_{g,s,t,b} = A_{g,s,t,b} \\
(0,\; r) & \text{otherwise}
\end{cases}
```

because $`r = r_p + y`$, with $`y \le 0`$, and $`r_p \ge 0`$ when the column
is below its own upper bound.  `spillover_dual`, `spillover_cost` and
`generation_cost` are written with these values.  A block with
$`\phi_{g,s,t,b} = 0`$ (a solar plant at night) gets no generation column
when the unit has no minimum, commitment, reserve or inertia provision:
`generation_sol` is written as 0 there, and there is no reduced cost and no
dual.  The row stays when $`A_{g,s,t,b}`$ is below the minimum generation (an
infeasible row, not crossed bounds) and under SDDP or cascade, whose
apertures rewrite it.
<!-- source: include/gtopt/bound_fold.hpp, source/generator_lp.cpp (fold_upper_bound) -->

**Capacity profiles.**  A `capacity_profile_array` entry is the
owner-tagged form of both profile rows: `owner_kind = "generator"`
builds the row of this section on the owner's generation columns,
`owner_kind = "demand"` the row of §5.4 bis on its load columns, with
`scost` as $c^{\text{spill}}$.  The legacy `generator_profile_array` and
`demand_profile_array` entries are folded into it when the case is
read, so both go through one LP assembly.  The owner must define a
`capacity` or an expansion (else the build fails); an owner with no
column in the stage (zero `pmax` in every block, not yet in service)
gets no row; a demand owner with `fail_segments` is rejected.  Rows,
columns and output files keep the legacy class names
(`GeneratorProfile`, `DemandProfile`).
<!-- source: source/capacity_profile_lp.cpp -->
<!-- source: include/gtopt/capacity_profile_traits.hpp -->

### 5.4 Demand Constraints

#### Demand Balance

When curtailment is allowed (every demand not marked `forced`):

```math
\ell_{d,s,t,b} + q_{d,s,t,b} = \overline{L}_{d,t,b}
\qquad \forall \; d, s, t, b
```

For a hard demand (`forced = true`), the load is fixed:

```math
\ell_{d,s,t,b} = \overline{L}_{d,t,b}
\qquad \forall \; d, s, t, b
```

where $\overline{L}_{d,t,b}$ is the scheduled demand at stage $t$, block $b$,
incorporating any demand profile scaling.

#### Curtailment Cost

$$
\text{cost}(q_{d,s,t,b}) = c_{d,t}^{\text{fail}} \cdot \omega_{s,t,b}
$$

where $c_{d,t}^{\text{fail}}$ is the demand's `fcost`, falling back to the
global `demand_fail_cost` (default 1000 \$/MWh).

#### Bus Balance Contribution

Demand contributes to the bus balance with a loss factor:

$$
\text{bus balance coefficient of } \ell_{d,s,t,b}: \quad -(1 + \lambda_d)
$$

where $\lambda_d$ is the demand-side loss factor.

#### Stepwise Curtailment Cost (`fail_segments`)

A demand may carry a stepwise value-of-lost-load curve with $K$ segments
$`\{(f_{d,k},\, c_{d,k,t})\}_{k=1}^{K}`$ — `Demand.fail_segments`, or the
global default `model_options.demand_fail_segments` for demands without
`fcost` / `fail_segments` (typical sources: PLP `FALLA_<bus>_1..4`, SDDP
`deficit_segments`, CNE CFLD 0–5/5–10/10–20/>20 %, PLEXOS `VoLL` +
`Internal VoLL`/`Level`).  Segment $k$ covers $`f_{d,k}\,\overline{L}_{d,t,b}`$
MW of curtailment priced at $c\_{d,k,t}$ (per-stage schedule).  An open last
segment takes the residual $f\_{d,K} = 1 - \sum\_{k<K} f\_{d,k}$; when all
fractions are explicit and sum to less than one, the remainder
$\phi_d = 1 - \sum_k f\_{d,k}$ is **firm** (non-curtailable) load.

The served load is split into $K$ tranche variables with plain column
bounds — no extra rows:

```math
\ell_{d,s,t,b} = \sum_{k=1}^{K} \ell_{d,k,s,t,b}, \qquad
\underline{\ell}_{d,k,t,b} \;\le\; \ell_{d,k,s,t,b} \;\le\; u_{d,k,t,b},
\qquad u_{d,k,t,b} = f_{d,k}\,\overline{L}_{d,t,b}
\;\bigl(+\,\phi_d\,\overline{L}_{d,t,b}\ \text{for}\ k = k^\star\bigr)
```

where $k^\star$ is the most expensive segment, so
$\sum_k u\_{d,k,t,b} = \overline{L}\_{d,t,b}$.  The per-segment curtailment
is $q\_{d,k,s,t,b} = u\_{d,k,t,b} - \ell\_{d,k,s,t,b}$ and
$q\_{d,s,t,b} = \sum_k q\_{d,k,s,t,b}$.  Each tranche enters the bus balance
(§5.1) and the capacity row with the same coefficient as $\ell\_{d,s,t,b}$,
and its objective contribution is the per-tranche substitution of the
curtailment cost:

```math
\sum_{k=1}^{K} c_{d,k,t}\,\omega_{s,t,b}\, q_{d,k,s,t,b}
\;=\;
\underbrace{\sum_{k} c_{d,k,t}\,\omega_{s,t,b}\, u_{d,k,t,b}}_{\text{objective constant}}
\;-\; \sum_{k} c_{d,k,t}\,\omega_{s,t,b}\, \ell_{d,k,s,t,b} .
```

The served-load floor
$`F_{d,t,b} = \max\bigl(L^{\min}_{d,t,b},\ \phi_d\,\overline{L}_{d,t,b}\bigr)`$
is distributed greedily over the tranche lower bounds
$\underline{\ell}\_{d,k,t,b}$ in decreasing cost order.  With
non-decreasing costs $c\_{d,1,t} \le \dots \le c\_{d,K,t}$ (convex curve)
this is exact: the tranches are perfect substitutes in every row, so the
LP curtails the cheapest segment first and realises the stepwise curve
without ordering constraints or binaries.  Decreasing costs are accepted
with a validation warning (the LP still curtails cheapest-first).
$K = 1$ reproduces the single `load` column of the `fcost` formulation
exactly; $K$ segments add $K-1$ columns per block and no rows.
Precedence per demand: `forced` (no curtailment) > `Demand.fail_segments`
> `Demand.fcost` > `model_options.demand_fail_segments` >
`model_options.demand_fail_cost`.

#### Optional Sink (`sink_price`)

A demand with `Demand.sink_price` $p_{d,t,b}$ set is optional
consumption: the served load is a free variable with no failure
variable and no curtailment baseline,

```math
\underline{L}_{d,t,b} \le \ell_{d,s,t,b} \le \overline{L}_{d,t,b},
\qquad
\text{cost}(\ell_{d,s,t,b}) = -p_{d,t,b} \cdot \omega_{s,t,b} \cdot \ell_{d,s,t,b},
```

so each absorbed MWh earns $`p_{d,t,b}`$ (a negative price is a cost).
The unused headroom $`\overline{L}_{d,t,b} - \ell_{d,s,t,b}`$ is not
unserved energy: it is not penalised and never written to `fail_sol`.
`fcost`, `fail_segments` and `demand_fail_cost` do not apply.  Against
an `fcost` demand with $c^{\text{fail}} = p$ the LP has the same columns
and rows; only the objective constant $`p \, \overline{L}`$ and the
failure output differ.  `opendss2gtopt` models a feeder's export through
the substation this way: a gtopt generator cannot absorb power (its
lower bound is $\max(0, p^{\min})$).

#### Minimum Energy Constraint (Optional)

A minimum energy requirement $E_d^{\min}$ [MWh] (`Demand.emin`) has two
formulations, chosen per demand by `Demand.emin_mode` (default
`model_options.demand_emin_mode`, itself `"served"` when unset; a demand
with `emin_period` and no `emin_mode` is `"served"`).
$c^{e}_{d,t}$ is `Demand.ecost` [\$/MWh], $\pi_s$ the scenario
probability, $\delta_t$ the stage discount factor.

**`served` (default): energy on the served load.**  The requirement is
on the served load $`\ell_{d,s,t,b} \in [\underline{L}, \overline{L}]`$
itself (no extra column), per period $`\mathcal{P}`$:

```math
\sum_{b \in \mathcal{P}} \ell_{d,s,t,b}\, \tau_b \;+\; u_{d,s,\mathcal{P}}
\;\ge\; E_d^{\min} \cdot h_{\mathcal{P}} / 24,
\qquad 0 \le u_{d,s,\mathcal{P}} \le E_d^{\min} h_{\mathcal{P}} / 24,
\qquad \text{cost}(u) = c^{e}_{d,t}\, \pi_s\, \delta_t\, u
```

(`emin_period = "day"`: $`\mathcal{P}`$ the 24 h windows of the real
block hours $`\tau_b`$, grouped as the battery cycle limit,
$`h_{\mathcal{P}}`$ their hours; `"stage"` or unset: one period,
$`\tau_b = \Delta_b`$, RHS $`E_d^{\min}`$).  The shortfall
$`u \ge 0`$ [MWh] (`eshort`) exists only when `ecost` is set; otherwise
the floor is hard.  This is a flexible load with an energy need (managed
EV charging: $`\overline{L}`$ = plugged cars × charger power, with
`sink_price: 0`).

**`lman` (legacy PLP managed demand).**  An extra load
$`\ell^{\text{man}}_{d,s,t,b} \in [0, E_d^{\min}/\Delta_b]`$ per block,
withdrawn from the bus balance as
$`(1+\lambda_d)\,\ell^{\text{man}}`$ and independent of
$`\overline{L}`$, with one stage row and a per-MWh reward:

```math
\sum_{b \in \mathcal{B}_t} \ell_{d,s,t,b}^{\text{man}} \cdot \Delta_b \;\le\; E_d^{\min},
\qquad
\text{cost}(\ell^{\text{man}}_{d,s,t,b})
  = -c^{e}_{d,t}\, \pi_s\, \delta_t\, \Delta_b\, \ell^{\text{man}}_{d,s,t,b}
\qquad \forall \; d, s, t
```

Here $c^{e}$ falls back to the top tranche cost of a stepwise curve,
then `fcost` at the stage's first block, then
`model_options.demand_fail_cost`; only when none resolves is the row an
equality.  When the floor is met and the ordinary load carries no value
(`fcost = 0`), the two formulations give the same dispatch and the
`lman` objective is lower by the constant
$`c^{e}_{d,t}\, \pi_s\, \delta_t\, E_d^{\min}`$; with `fcost > 0`
`served` counts the ordinary load toward $E_d^{\min}$ while `lman` adds
it on top.

### 5.4 bis Demand Profile Constraints

When a `DemandProfile` element is attached to a demand $d$, the served load
is tied to a time-varying profile factor $\phi_d(s,t,b) \in [0,1]$ with an
auxiliary unserved variable $q_{d,s,t,b}^{\text{prof}} \geq 0$.

The profile sets the load **asked for**:

```math
L^{\text{req}}_{d,s,t,b} = \min\bigl(\phi_d(s,t,b)\,\overline{C}_{d,t},\;
\overline{\ell}_{d,t,b}\bigr)
```

with $`\overline{C}_{d,t}`$ the capacity (its upper bound when it is
expandable) and $`\overline{\ell}`$ the `lmax`.  The unserved load of §5.4
is $`q^{\text{fail}} = L^{\text{req}} - \ell`$, never
$`\overline{\ell} - \ell`$: capacity the profile does not use is not
unserved and pays no failure cost.  $`q^{\text{fail}}`$ is a column priced
at the failure cost instead of the substitution of §5.4, so that a
sampled profile (SDDP aperture) moves it by a right-hand side:

- fixed capacity and no `lmax` below it: $`q^{\text{fail}}`$ and
  $`q^{\text{prof}}`$ are the same column, at `fcost + scost`;
- otherwise one more row,
  $`\ell_{d,s,t,b} + q^{\text{fail}}_{d,s,t,b} = L^{\text{req}}_{d,s,t,b}`$.

With several profiles on one demand the first active one sets
$`L^{\text{req}}`$.  The exogenous load of a reserve requirement and the
down reserve of the demand use $`L^{\text{req}}`$ too.
<!-- source: source/demand_lp.cpp (load_profile, add_to_lp), include/gtopt/profile_object_lp.hpp -->

This is the slack form of §5.3 (one LP column per block and one equality
row per block).  Unlike generator spillover, the unserved slack is always
kept (it carries the curtailment semantics and usually a cost) and the
available amount is **not** capped by the load limit `lmax`: profile
demand above `lmax` stays in $`q^{\text{prof}}`$, which pays `scost` only.
The slack is bounded by
$`0 \le q^{\text{prof}} \le \phi_d\,\overline{L}_{d,t}`$ (no-capacity-column
form).  A profile value above 1 triggers the same per-unit warning.

#### Profile Row — With Capacity Column

When the parent `Demand` carries an explicit capacity column $\bar{C}_{d,t}$
(either a constant capacity or an expansion variable), the profile ties
served load plus spillover to the scaled capacity:

```math
\begin{aligned}
\ell_{d,s,t,b} \;+\; q_{d,s,t,b}^{\text{prof}} \;-\; \phi_d(s,t,b)\,\bar{C}_{d,t} \;=\; 0
\qquad \forall \; s,t,b
\end{aligned}
```
<!-- source: include/gtopt/profile_object_lp.hpp:118-123 -->

#### Profile Row — Without Capacity Column

When no capacity column exists, the profile row uses the stage capacity
$\overline{L}_{d,t}$ on the RHS:

```math
\begin{aligned}
\ell_{d,s,t,b} \;+\; q_{d,s,t,b}^{\text{prof}} \;=\; \phi_d(s,t,b) \cdot \overline{L}_{d,t}
\qquad \forall \; s,t,b
\end{aligned}
```
<!-- source: include/gtopt/profile_object_lp.hpp:125-126 -->

#### Spillover Cost

The spillover column carries the `scost` coefficient, weighted by the usual
block cost factor:

$$
\text{cost}(q_{d,s,t,b}^{\text{prof}}) = c_{d,t}^{\text{spill}} \cdot \omega_{s,t,b}
$$
<!-- source: include/gtopt/profile_object_lp.hpp:97-108 -->

> **Activation.** The `DemandProfile` element requires the parent `Demand`
> to define either a `capacity` value or a capacity expansion; otherwise
> the profile is rejected during LP assembly.
> <!-- source: source/demand_profile_lp.cpp:40-47 -->

### 5.5 Transmission Line Constraints

#### Without Losses ($\lambda_l = 0$)

A single bidirectional flow variable $f_l$ is created:

```math
-\overline{F}_l^{ba} \;\leq\; f_{l,s,t,b} \;\leq\; \overline{F}_l^{ab}
\qquad \forall \; l, s, t, b
```

Bus balance contributions (line from bus $a$ to bus $b$):

$$
\text{At bus } a: \quad -f_{l,s,t,b}
\qquad\qquad
\text{At bus } b: \quad +f_{l,s,t,b}
$$

#### With Losses ($\lambda_l > 0$)

Separate forward and reverse flow variables are created:

```math
0 \;\leq\; f_{l,s,t,b}^{+} \;\leq\; \overline{F}_l^{ab}
\qquad
0 \;\leq\; f_{l,s,t,b}^{-} \;\leq\; \overline{F}_l^{ba}
```

Bus balance contributions for forward flow ($a \to b$):

```math
\text{At bus } a: \quad -f_{l,s,t,b}^{+}
\qquad
\text{At bus } b: \quad +(1 - \lambda_l) \, f_{l,s,t,b}^{+}
```

Bus balance contributions for reverse flow ($b \to a$):

```math
\text{At bus } b: \quad -f_{l,s,t,b}^{-}
\qquad
\text{At bus } a: \quad +(1 - \lambda_l) \, f_{l,s,t,b}^{-}
```

Losses are allocated at the receiving bus: the power arriving is
$(1 - \lambda_l)$ times the power sent.

When $\lambda_l$ is not given it is the secant at the rating,
$\lambda_l = R_l \overline{F}_l / V_l^2$, used when `loss_segments = 1`
(the default of earlier releases; 4 now).  It is exact only at the rating and
overstates the loss of every smaller flow.  Measured against AC losses
([line-loss accuracy](../methods/line-loss-accuracy.md); MATPOWER
networks, lines rated at about 2.5× the optimal flow, LP loss / AC loss
of the same dispatch, and LMP MAPE against the AC-OPF):

| Model | IEEE 14 | IEEE 118 | IEEE 300 |
|---|---|---|---|
| single secant ($K = 1$) | 3.3× / 0.86 % | 2.5× / 1.76 % | 2.0× / 2.90 % |
| `piecewise`, $K = 4$ | 1.2× / 0.18 % | 1.0× / 0.42 % | 1.0× / 1.11 % |
| `tangent_signed_flow`, $K = 6$ | 0.95× / 0.81 % | 0.83× / 0.73 % | 0.89× / 1.39 % |

gtopt warns when a single secant has $\lambda_l \geq 0.2$ (an unrated
line, $\overline{F}_l$ far above the flow), where it can shed load.

#### Transfer Cost

$$
\text{cost}(f_{l,s,t,b}^{+}) = \text{cost}(f_{l,s,t,b}^{-}) = c_{l,t} \cdot \omega_{s,t,b}
$$

#### Loss Models and the Default (`line_losses_mode`)

`line_losses_mode` (per line, else `model_options`) selects the loss
model.  The built-in default is `adaptive` with `loss_segments` $K = 4$
and `loss_thermal_cost` $c^{th}_l = 0.1$ \$/MWh; an explicit
`use_line_losses = false` wins over a `line_losses_mode` of the same
scope (the line, else `model_options`) and gives `none`.  Per-line
values win over the global ones, so a line with `use_line_losses =
true` keeps its losses under a global `false` (a warning counts such
lines); `model_options.line_losses_override = true` (CLI
`--no-line-losses` for the off case) applies the global switch to every
line instead.  A line with $R_l = 0$ or no rating is lossless in every
mode.

**Lossless verification run** (`model_options.lossless`; on by default
when the line losses are forced off).  Every element that converts energy
with $\eta < 1$ in both directions is a sink at a negative price: taking
$x$ MW in and giving $\eta x$ back burns $(1-\eta) x$, which pays when
$\pi < -(c_{in} + \eta c_{out})/(1-\eta)$.  The line losses are only the
visible case.  The verification run takes away the losses that give this
incentive: the conversion losses of batteries and the other storages
($\eta = 1$), the pump conversion (equal to that of the turbine on the
same arc), the shrinkage of fuel routes, the own use of gas compressors,
the reactive-segment losses of LinDistFlow, and the round trip of two
opposite conversions (electrolyser and fuel cell): the later one returns
what the earlier one took.  For consistency the standing (self-discharge)
loss of batteries and of every other non-water storage (the
`CarrierStorage` family: hydrogen, ammonia, thermal, commodity, diesel,
fuel oil, coal; and the `LngTerminal` boil-off, with its handling cost)
is off too, $\sigma = 0$, including the planning-wide
`battery_annual_standing_loss` default: the run removes every loss that
could create a fictitious electrical or network loss.  Water losses never
change.

Each pair is ONE signed column $p$, the only flow of the balances.
This covers a same-bus battery (its converter's discharge generator and
charge demand), a pump and its turbine, two opposite carrier conversions,
and two opposite fuel routes (`DieselRoute`, `FuelOilRoute`, `CoalRoute`)
between the same two nodes: the later route folds into the column of the
earlier one, and its output is the negative part of that column.  A
bidirectional `GasPipe` is one signed column already.  Two-column pairs
stay where the two sides are different exchanges or have their own
physics, and burn nothing at 100 %: a battery charged from its
`source_generator` on its internal bus, and two opposite gas compressors
(pressure-ratio rows by direction; no own use under the lossless mode):


```math
e_b = (1-\sigma\Delta_b)\,e_{b-1} - \Delta_b\, p_b, \qquad
-\overline{P}^{c} \le p_b \le \overline{P}^{d}.
```

It is never written as $p = g - d$ with $g, d \ge 0$: the split would let
both sides run again.  Rows of other elements that name one side are
rewritten on $p$ (`resolve_signed_flows`), with
$g = \max(p,0)$, $d = \max(-p,0)$:

| Row | On the signed flow | |
|---|---|---|
| balance, $g - d$ | $p$ | exact |
| $g + r \le \overline P^d$ | $p + r \le \overline P^d$ | the charge that can stop is headroom |
| $g - r \ge 0$ | $p - r \ge -\overline P^c$ | same, downwards |
| $g \ge m u$ | $p \ge m u - \overline P^c (1-u)$ | exact for $u$ = 0 or 1 |
| $d \ge m u^c$ (`commitment`, charge floor) | $-p \ge m u^c - \overline P^d (1-u^c)$, $-p \le \overline P^c u^c$ | exact for $u^c$ = 0 or 1 |
| $g \ge m$, $m > 0$ | $p \ge m$ | exact |
| $g_b - g_{b-1} \le R$ | $z_b - p_{b-1} \le R + \overline P^c$ | relaxed |
| $\sum_b g_b \le E$ (cycles), $g + d \le C$ | $z_b \ge p_b,  z_b \ge 0$ in place of $g_b$ | exact |

Lower limits on one side next to other terms are relaxed by the rating of
the opposite direction (the log names the rows); no row allows more
energy than $p$ carries.  An expandable rating enters as
$\lvert p\rvert \le C$, two rows.

Costs by direction stay, as an envelope on the one flow:

```math
\min\ \dots + \Delta_b\, z_b, \qquad
z_b \ge c_d\, p_b, \qquad z_b \ge -c_c\, p_b, \qquad c_d, c_c \ge 0,
```

so $z_b = \max(c_d p_b, -c_c p_b)$ at the optimum.  $z$ is in no balance:
it can over-state a cost, never create a flow.  The LP normalises both
rows by $\max(c_d, c_c)$; a zero cost adds neither column nor row.  The
same form prices the cycling of batteries, pump + turbine pairs, opposite
conversions, and `Line.tcost` on a line with one signed flow, in lossless
mode or not (a plain $c f$ would pay for the reverse flow).  A negative
cycling cost is an error; a negative `tcost` is ignored with a warning;
a credit for the energy a charging load takes is dropped.

What stays is the loss that no loop can use:

| Kept | Why it is no sink |
|---|---|
| evaporation, seepage (`Reservoir.annual_standing_loss`, `ReservoirSeepage`), spill, drain, `Waterway.lossfactor` | hydrology; cleared only on the two arcs of a signed pump + turbine pair, where the reversed flow would create water |
| fixed `ldf_ploss` | constant |
| `Generator.lossfactor` | the unit is paid for what it delivers; a negative price stops it |
| `Demand.lossfactor` | see below |

A demand that serves $x$ draws $(1+\lambda)x$.  With a value of service
$v \ge 0$ it serves $x$ when $v \ge (1+\lambda)\pi$, so at $\pi < 0$ it
serves all it may, with or without $\lambda$.  This holds for a fixed, a
curtailable and a flexible load: $\lambda x$ is tied to energy that is
really consumed and bounded by the load; no return flow lets it grow.  On
a battery or pump load in a signed pair the bus balance gets one
coefficient for both directions, so the loss cannot cycle either.

**Limits of the mode.**

- Two columns at equal rates, so a loop burns nothing but may appear as a
  tie: a battery or a pump + turbine pair on two buses
  (`source_generator`), several units on one arc, a turbine that may
  spill, travel time, a waterway with `fmin_rule`, a stepwise pump load, a
  `CarrierConverter` against a `CarrierProcess`, two opposite fuel routes.
  A `lossfactor` on the load or the generator of such a pair is still lost
  in a loop: set it to 0.
- Not covered, the losses stay: processes with several inputs, outputs or
  modes, and loops of three or more conversions (electricity → hydrogen →
  ammonia → electricity).
- The turbine of a pump keeps one rate for both directions:
  `production_factor_mode = taylor` runs as `iterative` on a signed pair,
  and every mode as `fixed` on two columns.

In this run the conversion losses above explain no negative LMP.  Look
for the angle coupling of the network, a minimum output or another
constraint first.

| Mode | Columns per line and block | Rows per line and block |
|---|---|---|
| `none` | signed $f_l$ | — |
| `linear` | $f^+_l, f^-_l$ (receiving end gets $(1-\lambda_l)f$) | — |
| `piecewise` (`loss_pwl_layout` ≠ `tangent`) = `bidirectional` | $f^\pm_l$, $K$ segments and a loss column per direction | link + loss row per direction (C62) |
| `piecewise` + `loss_pwl_layout = tangent` | $f^\pm_l$, one shared loss column | $K$ tangents on $f^+_l + f^-_l$ |
| `piecewise_direct` | $K$ segments per direction, no loss column | — (loss folded into the bus coefficients) |
| `tangent_signed_flow` | signed $f_l$, loss; $\lvert f\rvert$ proxy $v_l$ only with the opt-in `loss_flow_abs_cost` (never by default) | tangents or secants (C28 / C63); with $v_l$: $\lvert f\rvert$ rows, chord |

`adaptive` resolves per line at build time: `bidirectional` when the
line is expandable, `piecewise` otherwise (`dynamic` is not implemented
and falls back to `piecewise`; `piecewise_direct` on an expandable line
falls back to `piecewise`).  Converters (`plexos2gtopt`) write
`tangent_signed_flow` explicitly.
<!-- source: source/line_losses.cpp (resolve_mode, resolve_adaptive_dynamic) -->

#### Piecewise Quadratic Losses (`piecewise` / `bidirectional`)

Each direction $\pm$ with rating $`\overline{F}^\pm_l > 0`$ gets a flow
column $`f^\pm_l`$, $K$ segment columns and a loss column
$`\ell^\pm_l`$.  With the envelope $E_l$ (`loss_envelope` when set,
else the direction's rating), the segment width $w = E_l / K$ and the
nodes $`x_k = k\,w`$:

```math
f^{\pm}_{l,s,t,b} - \sum_{k=1}^{K} f^{\pm}_{l,k,s,t,b} = 0,
\qquad
\ell^{\pm}_{l,s,t,b} - \sum_{k=1}^{K} c_l\,(x_{k-1} + x_k)\, f^{\pm}_{l,k,s,t,b}
\;\in\; [-\,d_l,\; 0]
\qquad \text{(C62)}
```

with $c_l = R_l / V_l^2$,
$`0 \le f^\pm_{l,k} \le \min\bigl(w,\ \max(0, \overline{F}^\pm_l - x_{k-1})\bigr)`$
(the second term is the ordered-fill cap of `loss_segment_bound`,
default on) and $`0 \le \ell^\pm_l \le c_l (\overline{F}^\pm_l)^2`$.
The slopes $c_l(x_{k-1}+x_k) = c_l w (2k-1)$ increase with $k$, so the
minimised loss fills the segments in order and $`\ell^\pm_l`$ is the
secant PWL of $c_l f^2$ (exact at the nodes).  The loss row is an
equality ($d_l = 0$) for the `uniform` layout (`loss_pwl_layout`
default; `equal_error` is an alias) and ranged with
$d_l = c_l (w/2)^2$ for `midpoint`, which turns each chord into the
tangent at its segment midpoint (a de-biased estimate).  Past a
decoupled envelope the range $`[E_l, \overline{F}^\pm_l]`$ is covered
by extra segments on a geometric ladder $b_j$ with slope
$c_l(b_{j-1}+b_j)$, priced by `loss_overflow_cost` (below).

The bus balances get, per direction, $-f^\pm$ at the sending bus and
$+f^\pm$ at the receiving bus, and the loss column according to
`loss_allocation_mode`: $`-\ell^\pm_l`$ at the receiving bus
(`receiver`, the default of these per-direction modes), at the sending bus (`sender`), or
$`-\tfrac12\ell^\pm_l`$ at each end (`split`).  The loss column costs
$`c^{th}_l\,\omega_{s,t,b}`$ and each flow column the transfer cost
$`c_{l,t}\,\omega_{s,t,b}`$.  The two directions are independent, so
simultaneous $f^+, f^- > 0$ is LP-feasible; it does not pay while
$c^{th}_l$ exceeds half the magnitude of a negative bus-dual
pair-sum (see *Loss Thermal Cost* below).

With `loss_pwl_layout = tangent` a single loss column $\ell_l$ is shared
by both directions and bounded by $K$ tangent rows at the segment
midpoints $t_k = (2k-1)E_l/(2K)$:
$`\ell_l \ge 2 c_l t_k (f^+_l + f^-_l) - c_l t_k^2`$.
<!-- source: source/line_losses.cpp (add_direction, add_segments,
add_piecewise_shared, apply_loss_allocation, midpoint_debias_offset) -->

#### Quadratic Losses via `tangent_signed_flow` (Coffrin Outer Approximation)

When `line_losses_mode = "tangent_signed_flow"`, the line uses a SIGNED
flow column $f_l \in [-\overline{F}_l^{ba}, +\overline{F}_l^{ab}]$ (one
column per line + block, sign carries direction) and approximates the
convex quadratic loss curve

$$ \ell(f) = c_l \cdot f^2, \qquad c_l = R_l / V_l^2 $$

with $K$ TANGENT inequalities forming a piecewise-affine LOWER envelope:

```math
\ell_{l,s,t,b} \;\geq\; 2 \, c_l \, f_l^{(k)} \, f_{l,s,t,b}
   \;-\; c_l \, (f_l^{(k)})^2, \qquad k = 1, \dots, K
```

at $K$ tangent points $f_l^{(k)} = \overline{F}_l \cdot (2k - K - 1) / K$
spread on $(-\overline{F}_l, +\overline{F}_l)$.

To bound $\ell$ from above (preventing the LP from inflating it in
arbitrage scenarios with negative LMPs), an auxiliary
$|f|$-envelope variable $v_l \geq |f_l|$ encodes the absolute value
via two inequalities

```math
v_{l,s,t,b} \;\geq\; +f_{l,s,t,b}, \qquad
   v_{l,s,t,b} \;\geq\; -f_{l,s,t,b}
```

and a single secant chord bounds the loss column

```math
\ell_{l,s,t,b} \;\leq\; (c_l \, \overline{F}_l) \cdot v_{l,s,t,b}.
```

**No $v_l$ by default, any $L$.**  Unless the user sets
`loss_flow_abs_cost` (opt-in, see the $v$-pin note below), $v_l$, the
two $|f|$ rows and the chord are **not emitted on any line**, whatever
`loss_secant_segments` says: two-sided, one-way, with a decoupled
envelope or without a flow cap.  Every network model keeps ONE signed
flow variable per line.  $v_l$
(with its `loss_flow_abs_cost` pin) was there to keep the LP from
booking fictitious losses; that job is done by the loss cost
$c^{th}_l$ on $\ell$ (`loss_thermal_cost`, below), so $v_l$ is
redundant there.  Projected on $(f, \ell)$ it never cut anything: a
feasible $v_l$ exists iff
$`\max(|f|,\ \ell/(c_l\overline{F}_l)) \le v_l \le \min(S^{-1}(\ell),\ \overline{v}_l)`$
($S$ the lower PWL on $v_l$), i.e. iff $\ell \ge S(|f|)$ and
$`\ell \le c_l \overline{F}_l \overline{v}_l`$ — and the latter is
already implied by the column bound of $\ell$.  The chord was therefore
never a fictitious-loss guard ($v_l$ is only lower-bounded); all $v_l$
added was a toll of `loss_flow_abs_cost` per MWh of $|f|$.  The lower
rows go on $f$ directly (tangents) or on $\pm f$ as a row pair per
secant piece; the LP loses 1 column and 3 rows per (line, block).

**The same holds for $L > 1$ (checked 2026-12).**  With $L$ segment
columns $`v_{l,j} \in [0, w]`$, $w = \overline{F}_l / L$, the chord is
$`\ell \le \sum_j c_l w (2j-1)\, v_{l,j}`$ and the abs rows only bound
$`\sum_j v_{l,j}`$ from below.  For any feasible $(f, \ell)$ the point
$`v_{l,j} = w`$ (all $j$) is feasible
($`\sum_j v_{l,j} = \overline{F}_l \ge |f|`$) and gives the chord its
largest value
$`\sum_j c_l w^2 (2j-1) = c_l w^2 L^2 = c_l \overline{F}_l^2`$ — exactly
the column bound of $\ell$ (past a decoupled envelope the overflow
secants telescope to $`c_l \overline{F}_{phys}^2`$, again the bound).
So the projection of the $L$-segment form on $(f, \ell)$ is
$`S(|f|) \le \ell \le c_l \overline{F}_l^2`$, identical to the form
without $v$.  Only the pin made the tighter corner
$`\sum_j v_{l,j} = |f|`$ cost-preferred — at the price of the toll — and
the overflow $|f|$ columns carried the `loss_overflow_cost` price.
Without $v$ (the default) an $L > 1$ request without SOS2 therefore
builds the single-piece LP; `make_config` notes it once.  Per
(line, block) this removes the $L$ (+ overflow) $v$ columns, the two
abs rows (one equality on a one-way line) and the chord row.  The SOS2
$\lambda$ ladder (`loss_use_sos2`) never used $v$ and is unchanged.  A
one-way line without overflow keeps the single chord
$`\ell \le c_l \overline{F}_l\, s f`$ on $s \cdot f$ for every $L$
(not under `mean_value`).  Past a decoupled envelope with a finite
cap, a line without $v$ has no priced overflow tier: $c^{th}_l$ on
$\ell$ is its guard there (an unlimited line keeps the price on
$\ell$ above $`c_l\,\text{env}^2`$).

**PWL variants (`line_losses_pwl`).**  $K$ (`loss_segments`) counts the
pieces over the WHOLE signed range $[-\overline{F}_l, +\overline{F}_l]$:
$K = 8$ is $m = \lceil K/2 \rceil = 4$ pieces per flow direction.  Two
options choose the PWL shape of the loss rows (per line, else
`model_options`).  `line_losses_pwl` = `tangent` (outer approximation,
underestimates by at most $c_l(\overline{F}/K)^2$) | `secant` (inner
approximation, overestimates by at most $c_l\overline{F}^2/(4m^2)$;
exact at 0, at the nodes and at the rating) | `centered` (the secants
lowered by $c_l w^2/8$, error $\pm c_l\overline{F}^2/(8m^2)$) |
`mean_value` (the secants lowered by $c_l w^2/6$, zero mean error per
piece, pieces on the signed flow only); `line_losses_secant_nodes` =
`uniform` | `quadratic` places the secant-family nodes.  All are stamped as
$\ell \ge \dots$ rows; since $\ell$ is minimised it equals the chosen
PWL, so only `tangent` is a lower bound of the physics (`centered` and
`mean_value` are neither a lower nor an upper bound: both fall below
$c_l f^2$ near the nodes and lie above it at the piece midpoints).  The option was
called `line_losses_lower_bound` before (still accepted, deprecated).

* `line_losses_tangent_points` (only with `line_losses_pwl = tangent`,
  the default; ignored under `secant`) places the tangent points.
  $\ell \ge 0$ already is the tangent at $f = 0$, so a placement that
  leaves 0 out gets it for free:

  | value | points $f^{(j)}$ | max underestimate | at $\pm\overline{F}$ |
  |---|---|---|---|
  | `midpoint` (default) | $\overline{F}(2k-K-1)/K$, $k = 1..K$ | $c_l(\overline{F}/K)^2$ | $c_l(\overline{F}/K)^2$ |
  | `rating` | $`\pm j\,\overline{F}/m`$, $j = 1..m$ | $c_l(\overline{F}/2m)^2$ | exact |
  | `minimax` | $`\pm j\,\overline{F}/(m+\tfrac12)`$, $j = 1..m$ | $c_l\overline{F}^2/(2m+1)^2$ | $c_l\overline{F}^2/(2m+1)^2$ |

  `minimax` equi-oscillates: the error is the same at every tangent
  intersection and at the rating ($K = 8$: $1/81$ of $c_l\overline{F}^2$
  against $1/64$ for `midpoint`).  `rating` is exact where congested
  lines sit.

* `line_losses_pwl = secant` replaces the tangents by the
  secants of $c_l v^2$ through the nodes $`x_j = j\,\overline{F}_l/m`$,
  $j = 0..m$, stamped on the $|f|$ proxy $v_l$ (one row per piece):

```math
\ell_{l,s,t,b} \;\geq\; c_l\,(x_{j-1} + x_j)\, v_{l,s,t,b}
   \;-\; c_l\, x_{j-1}\, x_j, \qquad j = 1, \dots, m.
   \qquad \text{(C63)}
```

  Their maximum is the convex secant PWL of $c_l v^2$: exact at $0$, at
  every node and at $\overline{F}_l$, an OVERestimate by at most
  $c_l \overline{F}_l^2 / (4 m^2)$ at the piece midpoints.  Since
  $\ell$ is minimised, $v_l = |f_l|$ at the optimum.  Without $v_l$
  (SOS2 λ-form chord, or the two-sided single piece above) the rows go
  on $\pm f$ (a pair per piece); on a
  one-way line on $s \cdot f$.  With a chord of $L > 1$ secants
  (`loss_secant_segments` under SOS2 or the opt-in $v$ proxy) $m$ is
  rounded up to a multiple of $L$, so the secant PWL never exceeds the
  chord; without a chord (the default) $m$ is not rounded.  Past a decoupled
  `loss_envelope` the overflow ladder $b_j$ gets secant rows too, and
  an envelope above the flow cap raises the loss-column bound to the
  secant value at the cap.  The upper side (chord, column bound,
  $c^{th}_l$) is unchanged, so the negative-price exposure below
  is the same for every variant.

* `line_losses_pwl = centered` stamps the same rows lowered by
  $c_l w_j^2/8$, with $w_j = x_j - x_{j-1}$ the width of each piece
  ($w = \overline{F}_l/m$ on the uniform inner pieces):

```math
\ell_{l,s,t,b} \;\geq\; c_l\,(x_{j-1} + x_j)\, v_{l,s,t,b}
   \;-\; c_l\, x_{j-1}\, x_j \;-\; \tfrac{1}{8}\, c_l\, w_j^2,
   \qquad j = 1, \dots, m.
```

  With the floor $\ell \ge 0$ it stays exact at $0$; elsewhere the
  error equi-oscillates at $\pm c_l w^2/8 = \pm c_l\overline{F}_l^2/(8m^2)$
  (over at the piece midpoints, under at the nodes and by
  $c_l w^2/8$ at $\overline{F}_l$), half the bound of `secant` or of
  the `midpoint` tangents, with the rows and columns of `secant`.
  Pieces of other widths (the overflow ladder, the $L > 1$ rounding)
  are each lowered by their own $c_l w_j^2/8$, the same shift is
  applied to the $\pm f$ pairs and the one-way $s \cdot f$ rows, and
  the loss-column bound at the cap uses the shifted value.  The shift
  is one member of a family: $c_l w^2/4$ gives exactly the midpoint
  tangents, $c_l w^2/8$ is the minimax in absolute error.  `centered`
  targets $c_l f^2$ itself, which on IEEE 118 / 300 is 0.91–0.95× the
  AC loss of the same dispatch
  ([accuracy](../methods/line-loss-tsf-lower-bound.md)).

  The minimax shift is not unbiased, even for flows spread evenly over
  a piece: averaged over a piece the secant over-states $c_l f^2$ by
  $c_l w^2/6$, so `centered` keeps a mean bias of $+c_l w^2/24$ per
  piece.  That bias matters when most flows sit in the first piece: for
  an exponential flow density of mean $`0.05\,\overline{F}_l`$ and
  $K = 16$ it is about $`+14\,\%`$ of the loss.

* `line_losses_pwl = mean_value` lowers the secants by $c_l w_j^2/6$,
  the least-squares (mean-value, $L^2$) line of $c_l f^2$ on each
  piece, and always stamps them on the signed flow, a $\pm f$ pair per
  piece (one-way lines: $s \cdot f$):

```math
\ell_{l,s,t,b} \;\geq\; \pm\, c_l\,(x_{j-1} + x_j)\, f_{l,s,t,b}
   \;-\; c_l\, x_{j-1}\, x_j \;-\; \tfrac{1}{6}\, c_l\, w_j^2,
   \qquad j = 1, \dots, m,
```

  with $0 \le \ell_{l,s,t,b} \le c_l \overline{F}_l^2$.  On each piece
  the error $`\ell - c_l f^2 = c_l\,[(|f| - x_{j-1})(x_j - |f|) - w_j^2/6]`$
  has zero mean and lies in
  $`[-c_l w_j^2/6,\, +c_l w_j^2/12]`$: the PWL falls BELOW $c_l f^2$ near
  the nodes (by $c_l w_j^2/6$ at a node and at $\overline{F}_l$) and
  over it by $c_l w_j^2/12$ at the piece midpoints; $\ell \ge 0$ keeps
  it exact at $0$.  Of the secant family only `secant` never falls below
  the curve.  **Strict footprint**: under
  `mean_value` no $|f|$ proxy $v_l$, abs rows, chord, SOS2 λ ladder or
  overflow column is emitted on any line (`loss_secant_segments` and
  `loss_use_sos2` are ignored, with a one-shot warning): the loss
  column bound $c_l \overline{F}_l^2$ (the loss at the cap
  $\overline{F}_l = \max(\overline{T}^{ab}, \overline{T}^{ba})$; raised
  to the PWL value at the cap when a decoupled envelope above the cap
  puts it higher) is the only upper limit of $\ell$, and every other
  row on $\ell$ is a $\ge$ row.  Past a decoupled envelope below the
  cap the overflow ladder pieces are mean-value rows on $\pm f$ too.
  An unlimited line has no finite $c_l \overline{F}_l^2$: its loss
  above $c_l E_l^2$ is priced instead (*Unlimited lines* below).

* `line_losses_secant_nodes = quadratic` (secant-family shapes only)
  places the nodes at $x_j = \overline{F}_l (j/m)^2$, $j = 0..m$, so
  the widths grow linearly, $w_j = \overline{F}_l (2j-1)/m^2$: narrow
  pieces where the flows are.  The per-piece error scales with
  $c_l w_j^2$, so this cuts the error near zero flow by about $m^2$
  while the last piece is $(2m-1)/m$ times a uniform one (max error
  $`c_l w_m^2/6 = 0.92\,\%`$ of $c_l \overline{F}_l^2$ for $m = 8$).
  `uniform` (default) is $`x_j = j\,\overline{F}_l/m`$.  With a chord of
  $L > 1$ pieces (SOS2 or the opt-in $v$ proxy; `secant` / `centered`)
  the nodes stay uniform (the chord nodes must be secant nodes).

  **P2L** = `mean_value` + `quadratic`.  With $K = 16$ the PWL error,
  aggregated over uniform, exponential (mean $0.05$ and
  $`0.1\,\overline{F}_l`$) and half-normal ($\sigma = 0.1$ and
  $`0.3\,\overline{F}_l`$) flow densities, is below $`0.1\,\%`$ of
  $\sum c_l f^2$ (`test_line_losses_p2l.cpp`).  Same rows and nonzeros
  per line-block as `centered` on a two-sided single piece.  A small
  set of flows can be further off, up to the per-piece band above.

#### Losses of a Lossless Solution Served as Demand

A cascade level with `transition.demand_loss_estimate =
"previous_level"` has no loss variable.  The flows $\hat f_{l,s,t,b}$ of
the previous level's last forward (or simulation) pass give

```math
\hat\ell_{l,s,t,b} = \begin{cases}
\dfrac{R_l}{V_l^2}\, \hat f_{l,s,t,b}^{\,2} & R_l > 0 \\[1ex]
\lambda_l \lvert \hat f_{l,s,t,b} \rvert & R_l = 0
\end{cases}
```

and one factor per (stage, block),

```math
\varepsilon_{t,b} = \kappa \,
\frac{\sum_s \pi_s \sum_l \hat\ell_{l,s,t,b}}
{\sum_s \pi_s \sum_{d \in \mathcal{D}'} \hat L_{d,s,t,b}}
```

with $\pi_s$ the scenario probability, $\kappa$ = `demand_loss_scale`
and $\mathcal{D}'$ the demands that are not battery-charge or pump
loads.  Each $d \in \mathcal{D}'$ enters the bus balance with
$1 + \lambda_d + \varepsilon_{t,b}$ instead of $1 + \lambda_d$.  The
factor is a constant of the LP: it raises the served energy by the
estimated losses, uniformly over the demands, and does not change with
the flows of the level.


#### Loss Thermal Cost $c^{th}$ and the Negative-LMP Arbitrage Guard

The chord above only *upper*-bounds $\ell$; it does not stop the LP
from parking value in the loss column when the receiving/sending bus
duals make loss-dumping profitable.  Whenever the bus-dual pair-sum
goes negative — KVL congestion or curtailment can produce this even
with all-positive generation costs — an idle line can ride $\ell$ up
its chord to $c_l \overline{F}_l^2$, a fictitious energy sink.  The
sole monetisation of that channel is the loss column itself, so a
per-MWh loss price $c^{th}_l$ (JSON `loss_thermal_cost`, per line or
via the `model_options` default, which is $0.1$ \$/MWh when unset;
an explicit `0` disables it) is stamped **on the loss column only**.
In the literature this objective term is called a "loss penalty" (it
prevents fictitious losses under negative LMPs); gtopt treats it as the
cost of the heat the losses dissipate, hence the name *loss thermal
cost* (USD/MWh of losses):

```math
\Delta\,\text{OPEX}_{l,s,t,b}
   \;=\; c^{th}_l \cdot \omega_{s,t,b} \cdot \ell_{l,s,t,b}.
```

Because $v_l$ never enters a bus balance, pricing the loss column
alone closes both the idle-line sink and the chord residual.  Loss
dumping earns $|\pi_a + \pi_b| / 2$ per MWh, so the guard is sized

```math
c^{th}_l \;\geq\; \tfrac{1}{2}\,
   \bigl| \text{worst credible } (\pi_a + \pi_b) \bigr|
   \quad (+\,\text{margin}),
```

after which the arbitrage is blocked.  Its incidence on legitimate
operation is *loss*-scaled (overhead $`\approx 2\lambda_l\,c^{th}_l`$
per marginal MWh, $\lambda_l = R_l \overline{F}_l / V_l^2$ — a few
percent), **not** a per-MWh toll on flow.  Set $c^{th}_l$ on
flagged corridors and re-run: the sink migrates to the next unguarded
lossy line, so iterate until no new flags.

**Residual exposure.**  The default $c^{th}_l = 0.1$ \$/MWh
(with `tangent_signed_flow`, the mode the converters write, or the
`adaptive` piecewise default) is the best pure-LP guard under negative
duals.  It is not a bound on every
outcome: in any block where line $l$ has a negative LMP at either
end (or a negative dual sum $\pi_a + \pi_b$) and

```math
c^{th}_l \;<\; \tfrac{1}{2}\,\bigl|\pi_a + \pi_b\bigr|
```

the guard no longer rules out loss arbitrage; only a larger
$c^{th}_l$ or the SOS2 $\lambda$-form below closes it.  The
default post-check `gtopt_check_output` / `run_gtopt`
(`loss_thermal_cost_exposure`, `scripts/gtopt_check_output/_loss_exposure.py`)
measures this residual on the written output: share of line-hours in
that region per loss mode, the worst lines with the $c^{th}$ that
would close them, and whether loss above the physical
$c_l f^2$ (beyond a tolerance) or phantom bidirectional flow is
actually realised there.

> **$v$-pin (`loss_flow_abs_cost`, opt-in).**  Unset (the default,
> there is no default value): no $v_l$ exists on any line.  Set to any
> value $\ge 0$ (per line or via `model_options`; the per-line value
> wins): every non-SOS2 `tangent_signed_flow` line builds the proxy
> $v_l$ (any $L$, with the overflow / unlimited $|f|$ columns past a
> decoupled envelope) and its columns carry the degeneracy pin
> $\varepsilon^{\text{pin}}\_l$ [\$/MWh, real cost units before
> `scale_objective`]; `0` builds the proxy at zero cost.  It forces
> $\sum\_\ell v\_{l,\ell} = |f_l|$ at the optimum so the chord stays
> anchored to the piecewise secant.  **LMP effect:** with
> $\sum\_\ell v\_{l,\ell} = |f_l|$ the pin is a toll of
> $\varepsilon^{\text{pin}}\_l$ per MWh of flow in the flow direction,
> so the nodal-price difference across each lossy line shifts by at
> most $\approx \varepsilon^{\text{pin}}\_l$ (e.g. 0.001 \$/MWh, the
> 2026-07..12 default;
> a path through $n$ lossy lines by at most
> $`\approx n\,\varepsilon^{\text{pin}}`$).  The value must survive
> `scale_objective`: the former internal constant $10^{-6}$ \$/MWh
> landed at $10^{-9}$ in the LP, below every solver's dual tolerance
> (pin ineffective) and stretching the objective range to 9 decades;
> $10^{-3}$ lands at $10^{-6}$.  `loss_flow_abs_cost = 1e-6`
> reproduces the former LP exactly.  The user
> $c^{th}_l$ is **not** charged on $v_l$ —
> doing so would turn $c^{th}_l$ into a transport toll on all
> legitimate flow.  The pin is not gated on $c^{th}_l$: setting the
> option is the explicit request.  `linear` and `piecewise_direct` have no loss column and
> cannot be guarded by $c^{th}$; the exact fix there is the SOS2
> $\lambda$-form below.

#### L-Secant Chord with SOS2 Fill-Order

When `loss_secant_segments = L > 1` AND `loss_use_sos2 = true` the
single $v_l$ auxiliary is replaced by the **$\lambda$-form** of the
piecewise chord.  With $w_l = \overline{F}\_l / L$, the $2L+1$
breakpoints $b_j = (j - L) w_l$, $j = 0, \ldots, 2L$, cover
$[-\overline{F}\_l, +\overline{F}\_l]$ and carry convex weights
$\lambda_{l,j,s,t,b} \in [0, 1]$:

```math
\sum_{j=0}^{2L} \lambda_{l,j,s,t,b} = 1, \qquad
\sum_{j=0}^{2L} b_j \, \lambda_{l,j,s,t,b} = f_{l,s,t,b}, \qquad
\ell_{l,s,t,b} \;\leq\; \sum_{j=0}^{2L} c_l \, b_j^2 \, \lambda_{l,j,s,t,b},
```

```math
\text{SOS2}\big( \lambda_{l,0}, \, \lambda_{l,1}, \, \ldots, \, \lambda_{l,2L} \big).
```

The SOS2 declaration lets at most two **adjacent** weights be non-zero,
so $f$ is interpolated between two neighbouring breakpoints and the
upper bound on $\ell$ is the secant of $c_l f^2$ on that segment: the
piecewise chord is **tight at every breakpoint** and overestimates by
at most $c_l \cdot (w_l / 2)^2$ between breakpoints.  Worst-case
overstatement therefore decays as

```math
\mathrm{gap}_{\max}(L) \;=\; \frac{c_l \cdot \overline{F}_l^2}{4 L^2}
   \;=\; \mathcal{O}(1/L^2).
```

Doubling $L$ cuts the worst-case gap by 4.  This converts the line
flow + loss assembly from a pure LP into a MILP for the lines flagged
with `loss_use_sos2 = true`; the cost is paid only for the targeted
"offender" lines whose envelope-to-peak-flow ratio is large.  (A decoupled `loss_envelope` adds
the overflow breakpoints $\pm b_j$ to the same ladder, see below.)

**Solver support.**  Native SOS2 is available in CPLEX (`CPXaddsos`,
`CPX_TYPE_SOS2`), Gurobi (`GRBaddsos`, `GRB_SOS_TYPE2`) and SCIP
(`SCIPcreateConsBasicSOS2`).  HiGHS has no SOS constraints, the CBC/OSI
bridge exposes none, and MindOpt 2.3.0 is excluded on purpose (it
mis-handles SOS2).  On those backends `model_options.sos2_fallback`
decides: `error` (default) rejects the LP at load time with a message
naming the fix, never dropping the SOS2 set silently; `binary` replaces
the SOS2 set by the equivalent binary encoding (Vielma 2015 §3) with
segment selectors $`z_{l,k} \in \{0, 1\}`$, $k = 0, \ldots, 2L-1$
(segment $[b_k, b_{k+1}]$):

```math
\sum_{k=0}^{2L-1} z_{l,k,s,t,b} = 1, \qquad
\lambda_{l,j,s,t,b} \;\leq\; z_{l,j-1,s,t,b} + z_{l,j,s,t,b}
\quad (z_{l,-1} = z_{l,2L} = 0),
```

i.e. $2L$ binaries and $2L+2$ rows per (line, block), the same feasible
set and optimum.  `binary_always` uses this encoding on every backend
(cross-check against native SOS2).  See the per-solver table in
[`docs/solvers.md`](../solvers.md#sos2-special-ordered-sets).

References: Beale & Tomlin 1970 (SOS2 piecewise-linear envelope);
Vielma 2015, SIAM Review 57(1):3–57 (binary SOS2 encodings);
Coffrin & Van Hentenryck 2014 (signed-flow outer approximation);
Zhao, Tanneau & Van Hentenryck 2022 arXiv:2112.10975.

#### Decoupled Loss Envelope (`loss_envelope`)

By default every PWL loss mode spreads its $K$ tangent points / secant
segments (and the $L$ chord segments of `tangent_signed_flow`) over
$[0, \overline{F}_l]$, the flow cap.  `Line.loss_envelope` $= E_l$
decouples the two: the fine resolution is placed on the realistic
loading range $[0, E_l]$ (typically the original rating of a line whose
cap was lifted, e.g. PLEXOS `Enforce Limits = 0` lines emitted with
$`\overline{F}_l = 10\,E_l`$), while the flow bound stays at
$\overline{F}_l$.  The envelope **never caps the flow**, and the loss
past it stays **quadratic** (PLEXOS keeps $\ell = c_l f^2$ above the
rating; a linear extrapolation on the last segment's slope would
under-state it by about $2\times$ at $3 E_l$).

**Unlimited lines are lossless by default**
(`model_options.unlimited_line_losses`).  A line with no flow cap
($`\overline{F}_l`$ unset) or a placeholder cap
($`\overline{F}_l \ge 9999`$ MW: the "unlimited" value of MATPOWER /
PSS/E / PLP data, or a hand-written $`10^6`$ / $`10^{30}`$), with no
`loss_envelope` and not expandable, is an **unlimited** line: if its
limit does not matter, neither do its losses.  Under the default
`unlimited_line_losses = none` it is built lossless whatever its loss
mode: ONE free signed flow column
$`f_{l,b} \in [-\overline{F}_l, \overline{F}_l]`$ (unbounded when
unset), the same column as `line_losses_mode = none`, so no
$`f^+ = f^-`$ circulation can exist by construction.  The count and the
names of such lines are logged once per run.  `unlimited_line_losses =
tangent_signed_flow` keeps their losses with the `tangent_signed_flow`
model (single signed flow column) over the envelope $`E_l`$ below, the
only loss model the unlimited-capacity matrix test proves free of
phantom losses under negative prices; `keep` is the historical
behaviour described next (the line's own loss mode).

**Unrated lines with losses** (#970; `unlimited_line_losses
= tangent_signed_flow | keep`).  Such a line has no physical range:
spreading $K$ segments over $\pm 9999$ MW makes the first secant
thousands of MW wide (WSCC 9: 508 MWh of LP losses against 48.5 MWh
AC, with load shed).  Unless `loss_envelope` is set, it gets the
decoupled envelope

```math
E_l = \min\Bigl(\sum_g \max_b \overline{P}_{g,b},\;
      1.2 \max_b \sum_d \overline{L}_{d,b}\Bigr),
```

the per-stage generator capacity, or the peak system demand plus a
20 % loss margin (in a DC network without phase-shifter loops each MW on
a line is delivered to a load or lost on the way).  The flow cap is not
changed; flow past $E_l$ keeps the overflow ladder below.  The number of
unrated lossy lines is logged once per stage.  The fix at the source is
to leave `tmax` empty for an unrated branch.  Only when neither side is
defined (no generator capacity, no demand) is the line modelled
lossless, with a warning.

When $\overline{F}_l > E_l$, the range $[E_l, \overline{F}_l]$ is
covered by a coarse geometric ladder

```math
b_j = E_l \, (\overline{F}_l / E_l)^{j/M}, \quad j = 0, \dots, M,
   \qquad M = \Bigl\lceil \frac{\ln(\overline{F}_l / E_l)}{\ln 1.4}
   \Bigr\rceil \;(\le 16),
```

so $b_j / b_{j-1} \le 1.4$.  Each emitter adds:

* **Tangent rows** (`tangent_signed_flow`, `piecewise` + `tangent`
  layout) at $\pm E_l$ and $\pm b_j$:
  $\ell \ge 2 c_l b_j f - c_l b_j^2$.
* **Secant row pairs** (`tangent_signed_flow` with a secant-family
  `line_losses_pwl`): the $\pm f$ rows of the pieces $[b_{j-1}, b_j]$.
* **Secant segments** (`tangent_signed_flow` with the opt-in $v$ proxy, and the
  per-direction `bidirectional` / `piecewise` secant layouts):
  overflow columns $u_j \in [0, b_j - b_{j-1}]$ with chord/loss slope
  $c_l (b_{j-1} + b_j)$; in `tangent_signed_flow` they join the
  abs-rows $\sum v + \sum u \ge \pm f$, and in the per-direction
  model they join the link row while the $K$ inner segments keep their
  width cap.
* **SOS2 breakpoints** ($\lambda$-form): extra breakpoints $\pm b_j$
  with chord value $c_l b_j^2$.
* **Direct segments** (`piecewise_direct`): the $K$ segments cover
  $[0, E_l]$ and overflow segments $[b_{j-1}, b_j]$ with loss factor
  $c_l (b_{j-1} + b_j)$ cover the rest, so
  $\sum$ widths $= \overline{F}_l$ and the flow cap is unchanged.

Between consecutive points $a < b$ both the tangent and the secant
error of $c_l f^2$ peak at $f = (a+b)/2$ with relative size
$`\bigl((b-a)/(b+a)\bigr)^2 \le (0.4/2.4)^2 \approx 2.8\,\%`$, so the
loss past the envelope is within $`\approx 2.8\,\%`$ of $c_l f^2$ from
both sides.  The construction is LP-valid: the slopes increase, so the
smallest chord value reachable for a given $|f|$ is the bottom-up
fill — the piecewise secant — which lies above $c_l f^2$ and therefore
above every tangent row; the upper (chord) and lower (tangent) bounds
never conflict for $|f| \le \overline{F}_l$.  The loss-column bound
uses $c_l \max(\overline{F}_l, E_l)^2$.  With no headroom
($\overline{F}_l \le E_l$) or `loss_envelope` unset, no overflow
rows/columns are emitted and the LP is identical to the
non-decoupled formulation.

#### Overflow-Tier Price (`loss_overflow_cost`)

The overflow tier is an energy sink unless it is priced.  Under a
negative bus price (a reserve requirement that falls with generation,
curtailment, or KVL congestion with all-positive costs) the LP inflates
the overflow columns past $|f|$ (or circulates $f^+ = f^-$ past $E_l$)
and rides the loss up to $c_l \overline{F}_l^2$ at **any** flow: a
$(\overline{F}_l / E_l)^2$-fold larger sink than the in-envelope
residual $c_l E_l^2$ (100× for the PLEXOS $10\times$ case).  No chord
can close it: any convex (pure-LP) set that contains the two exact
points $(\pm \overline{F}_l, c_l \overline{F}_l^2)$ also contains their
midpoint $(0, c_l \overline{F}_l^2)$.

`tangent_signed_flow` with a single chord piece and a finite cap has no
overflow tier: its loss rows go on up to $\overline{F}_l$, the loss
column is bounded by $c_l \overline{F}_l^2$, `loss_overflow_cost` is
not charged and $c^{th}_l$ is the guard, so under bus prices below
$-c^{th}_l$ the sink is $c_l \overline{F}_l^2$.

In the other forms gtopt prices the tier.  With $\kappa_l$ the overflow price
[\$/MWh] (JSON `loss_overflow_cost`, per line or via `model_options`;
an explicit `0` disables it; unset, it defaults to the case's own global
`demand_fail_cost`, e.g. the PLEXOS VoLL 467.19 \$/MWh of CEN PCP cases,
itself $1000$ \$/MWh when unset, and falls back to $1000$ \$/MWh with a warning
when it is an explicit 0;
per-demand `fcost` overrides are not consulted, since the price belongs
to a line and the global value is the case's reference VoLL), every overflow
column carries the objective cost $\kappa_l$ times the loss it adds:

| Mode | Overflow column | Cost per unit |
|------|-----------------|---------------|
| `tangent_signed_flow` (opt-in $v$ proxy) | $u_j$ | $`\kappa_l\, c_l (b_{j-1} + b_j)`$ |
| `tangent_signed_flow` + SOS2 | $\lambda_j$ at $\pm b_j$ | $`\kappa_l\, c_l (b_j^2 - E_l^2)`$ |
| `bidirectional`, `piecewise` (secant layouts) | overflow segment $j$ | $`\kappa_l\, c_l (b_{j-1} + b_j)`$ |
| `piecewise_direct` | overflow segment $j$ | $`\kappa_l\, c_l (b_{j-1} + b_j)`$ (+ `tcost`) |
| `piecewise` + `tangent` layout | $\ell^{\text{ov}} \ge \ell - c_l E_l^2$ | $\kappa_l$ |

all weighted by $\omega_{s,t,b}$.  In every mode the tier then costs
exactly $\kappa_l$ per MWh of loss above $c_l E_l^2$:

* **Fictitious loss** through the tier costs $\kappa_l$ per MWh, so it
  is bought only when a bus incentive exceeds $\kappa_l$.  The sink cap
  returns to the in-envelope residual $c_l E_l^2$ (itself governed by
  $c^{th}_l$ or SOS2, as before the ladder existed).  In the SOS2
  form the price also protects the LP relaxation.
* **Genuine overload** ($|f| > E_l$) pays
  $`\kappa_l\,\bigl(\text{chord}(|f|) - c_l E_l^2\bigr)`$: the flow stays
  feasible, the loss stays within $`\approx 2.8\,\%`$ of $c_l f^2$, and
  the marginal LMP spread across the line grows by
  $\kappa_l \cdot c_l (b_{j-1} + b_j) \approx 2\kappa_l c_l |f|$.  This
  distortion is unavoidable for any LP guard: by the midpoint argument
  the sink point costs the average of the two genuine extreme points,
  so blocking an incentive $I$ requires charging genuine overloads at
  least $I$ per MWh of loss above the envelope.  $\kappa_l$ trades the
  largest incentive blocked against that distortion; the default
  ($\kappa_l$ = the case's `demand_fail_cost`) makes burning a MWh in
  the tier never cheaper than shedding one.
* **No change** when $|f| \le E_l$ and no incentive exists: the tier is
  then idle (the rising prices also fix its bottom-up fill), so the
  optimum is the unguarded one.

**Unlimited lines.**  A line with a `loss_envelope` but no flow cap
(`tmax` / capacity unset, $\overline{F}_l = \infty$) has no finite end
for the ladder.  Each emitter then adds ONE unbounded overflow column
past $E_l$, priced like the ladder ($\kappa_l$ per MWh of the loss it
carries):

| Mode | Unbounded overflow column | Loss slope | Cost per unit |
|------|---------------------------|------------|---------------|
| `tangent_signed_flow` (default, no $v$) | $\ell^{\text{ov}} \ge \ell - c_l E_l^2$, unbounded | — | $\kappa_l$ |
| `tangent_signed_flow` (opt-in $v$ proxy) | $u \ge 0$ in the abs rows | $2 c_l E_l$ | $2\kappa_l c_l E_l$ |
| `tangent_signed_flow` + SOS2 | $u^\pm \ge 0$, $f = \sum_l b_l \lambda_l + u^+ - u^-$ | $2 c_l E_l$ | $2\kappa_l c_l E_l$ |
| `bidirectional`, `piecewise` (secant layouts) | segment $K+1$ (the $K$ inner segments keep their width cap) | last inner slope $c_l (b_{K-1} + E_l)$ | $\kappa_l$ × slope |
| `piecewise_direct` | segment $K+1$ | $c_l w (2K-1)$, $w = E_l / K$ | $\kappa_l$ × slope (+ `tcost`) |
| `piecewise` + `tangent` layout | $\ell^{\text{ov}} \ge \ell - c_l E_l^2$, unbounded | — | $\kappa_l$ |

In the tangent families the envelope tangents at $\pm E_l$ are added
too, so $\ell$ reaches $c_l E_l^2$ at the envelope; the overflow chord
slope $2 c_l E_l$ is that tangent's slope, hence never below a tangent
row.  Past $E_l$ the loss continues linearly (below $c_l f^2$; set a
finite `tmax` to get the quadratic ladder).  Before this tier existed
the flow past $E_l$ rode an unbounded segment or loss column priced
only at $c^{th}_l$ — a free energy sink under bus prices below
$-c^{th}_l$ — and in `tangent_signed_flow` the $|f|$ ladder
stopped at $E_l$, so the envelope capped the flow.  `linear` losses
have no loss column; `make_config` warns for them on unlimited lines
too.  Finite-`tmax` LPs are unchanged.

The `midpoint` layout's de-biased loss row is two-sided,
$`-s\,(w/2)^2 c_l \le s\,\ell - \sum_k s\,\text{loss}_k\,\text{seg}_k \le 0`$:
the one-sided form left $\ell$ free up to its column bound (a
sink of $c_l \max(\overline{F}_l, E_l)^2$ per direction at any flow).
`linear` has no loss column and remains exposed to circulation
$f^+ = f^-$ up to $\overline{F}_l$; gtopt warns when a `linear` line
has $\overline{F}_l > E_l$.

#### Thermal Limit with Losses (`line_thermal_limit_mode`)

With losses the power that enters a line at its sending bus and the
power that leaves it at the receiving bus differ by the loss
$\ell_l^{dir}$.  The thermal rating $\overline{F}_l^{dir}$ (`tmax_ab` /
`tmax_ba`; on expandable lines also the installed capacity) is a
current limit, so physically it binds at the larger, sending end.  Which
quantity the LP limits is selected per line by
`line_thermal_limit_mode` (else `model_options.line_thermal_limit_mode`,
else `flow`):

| Mode | Constraint per direction | Notes |
|------|--------------------------|-------|
| `flow` (default) | $f_l^{dir} \le \overline{F}_l^{dir}$ | Column bound only; no extra row |
| `sending` | $`f_l^{dir} + a_l\,\ell_l^{dir} \le \overline{F}_l^{dir}`$ | $a_l$ = sending-bus loss share |
| `full` | $f_l^{dir} + \ell_l^{dir} \le \overline{F}_l^{dir}$ | Allocation independent |

$a_l$ is the share of the loss that `loss_allocation_mode` books at the
sending bus: $0$ for `receiver`, $\tfrac12$ for `split` (and always for
`tangent_signed_flow`), $1$ for `sender`.  Under `receiver` allocation
the flow variable already is the sending-end power, so `sending` adds
nothing and `flow` is the sending-end limit.  Under `split` the flow
variable is the midpoint flow, so `sending` limits both ends, which is
the two-end limit of MATPOWER / PowerModels [[34]](#ref34).  `full`
matches the PyPSA convention $|p| + \psi \le \overline{F}$
[[35]](#ref35).  It is conservative by $`(1-a_l)\,\ell`$ against the
sending end.

Per loss mode:

* **Per-direction loss columns** (`bidirectional`, `piecewise`): one
  row $`f^{\pm} + a\,\ell^{\pm} \le \overline{F}^{\pm}`$ per direction.
* **Shared-loss `piecewise` + `tangent` layout**: the single loss
  column $\ell$ serves both rows.
* **`tangent_signed_flow`**: two rows,
  $`+f + a\,\ell \le \overline{F}^{ab}`$ and
  $`-f + a\,\ell \le \overline{F}^{ba}`$, on the signed flow.
* **`piecewise_direct`**: one row per direction,
  $`\sum_k (1 + a\,\lambda_k)\,\text{seg}_k \le \overline{F}^{dir}`$.
* **`linear`**: the loss is $\lambda f$, so no row is needed.  The
  column bound becomes $f \le \overline{F}/(1 + a\lambda)$ and the
  capacity coefficient becomes $-(1 + a\lambda)$.
* **`none`**: unaffected.

On expandable lines the capacity rows carry the same loss term,
$`\bar{x}_l - f_l^{dir} - a\,\ell_l^{dir} \ge 0`$.  The rows are named
`thermalp` / `thermaln`.

The normal-rating band (`tmax_normal_*` with `overload_penalty`
$p^{ov}\_l$) uses the same loaded quantity.  With an overload slack
$`o_l^{dir} \in [0,\, \overline{o}_l^{dir}]`$ costing
$`p^{ov}_l\,\omega_{s,t,b}`$ (a signed flow has ONE column
$`o_l = o_l^{ab} = o_l^{ba}`$ in both rows, bounded by the larger
$\overline{o}$: only one row can bind, so the cost is
$`p^{ov}_l \max(0,\ f - F^{n,ab},\ -f - F^{n,ba})`$, the epigraph used
for the battery throughput cost; the lower ratio bound of the other
direction, if any, is a row):

```math
f_l^{dir} + a_l\,\ell_l^{dir} - o_l^{dir} \;\le\; F^{n,dir}_l
```

One row per direction in every flow representation, with $a_l = 0$
under `flow`: the $f^{\pm}$ columns, the segments
$`\sum_k (1 + a\,\lambda_k)\,\text{seg}_k`$ of `piecewise_direct`, and
the signed flow $f$ of `tangent_signed_flow` and of lossless lines
(`none`, $R = 0$), loaded $+f$ A→B and $-f$ B→A:

```math
-f_l - o_l^{ba} \;\le\; F^{n,ba}_l \qquad \text{(signed flow, B→A)}
```

The slack bound $\overline{o}$ follows `overload_slack_bound` (per line,
else `model_options`) with ratio $\rho$ = `max_overload_ratio`
(default 1.5):

- `thermal` (default):
  $`\overline{o} = \min(\overline{F} - F^{n},\;\rho\,F^{n})`$ — the conductor's
  thermal headroom (on DLR lines the
  IEEE 738 emergency rating at `tmax_conductor_emergency` minus the
  normal rating at `tmax_conductor`, so the band is exactly
  $[F^n, \overline{F}]$), never above $`\rho\,F^n`$; $`\rho\,F^n`$ alone when
  there is no finite hard cap;
- `ratio`: $`\overline{o} = \rho\,F^{n}`$;
- `unbounded`: no bound (the hard cap still applies through the flow
  bound / thermal rows).

The default $\rho = 1.5$ (flow $`\le 2.5\,F^n`$) is a guard rail above
the reported DLR gains: about 10–25 % over static ratings in the U.S.
DOE Smart Grid Demonstration projects [[39]](#ref39) (Oncor
[[40]](#ref40)), averages up to ~40 % at windy sites and outliers of
50–72 % [[41]](#ref41), while DLR can also fall below the static rating
30–40 % of the time [[42]](#ref42).  Emergency tiers in practice are
owner-defined (long-term emergency over 4–12 h, short-term emergency
over ~15 min) [[43]](#ref43), [[44]](#ref44).

When the slack sits at a finite bound that depends on the ratings
($\overline{o} = \overline{F} - F^n$ or $\rho F^n$), the reported span
duals add the slack's reduced cost $r$ times
$\partial\overline{o}/\partial T$ ($+r$ to the emergency span, $-r$ or $\rho r$
to the normal
span), so $\partial z/\partial T$ is well defined even at the degenerate
vertex where the flow equals the emergency rating.

The term $`a_l\,\ell_l^{dir}`$ is written per loss mode exactly as in the
thermal-limit rows ($\pm f$ for `tangent_signed_flow`,
$`\sum_k (1 + a\lambda_k)\,\text{seg}_k`$ for `piecewise_direct`,
$(1 + a\lambda) f$ for `linear`).  Under `flow` ($a_l = 0$) the band is
the historical $f^{\pm} - o \le F^n$, emitted only for modes with a
$f^{+}/f^{-}$ column.

**Duals.**  The output reports the shadow prices of the limit rows in
\$/MWh (back-scaled like every row dual): `Line/thermalp_dual`,
`Line/thermaln_dual` for the rows above and `Line/capacityp_dual`,
`Line/capacityn_dual` for the capacity rows of expandable lines.  Both
are $\le 0$ when binding, the same sign as the reduced cost of a flow
column at its upper bound.  For receiver allocation and `full`, a
congested line whose marginal loss slope at the operating point is
$\ell'$ has

```math
y^{th} \;=\; -\,\frac{\pi_b\,(1 - \ell') - \pi_a - c^{th}_l\,\ell'}
   {1 + \ell'}
```

because relaxing $\overline{F}$ by 1 MW admits only $1/(1 + \ell')$ MW
more flow.  Under
`flow` the same rent appears as the reduced cost of $f^{dir}$ (`flow_cost`)
only where the flow column itself carries the limit (`none`, `linear`,
`tangent_signed_flow`).  `flow_cost` is the reduced cost of the SIGNED
flow: negative at the A→B limit, positive at the B→A limit (lossless:
$\pi_a - \pi_b$), 0 when the line does not bind.  In the segment-based PWL modes (`piecewise`,
`bidirectional`, `piecewise_direct`) the segment widths add up to
$\overline{F}_l^{dir}$, so the limit is implied by the segment bounds
and the rent is spread over segment reduced costs that are not written
out: `flow_cost` is empty for those lines.  Use `sending` / `full` when
the limit dual is needed, or recover it from the LMPs as
$\pi_b(1-(1-a)\ell') - \pi_a(1+a\ell')$ (see
`cases/line_limit_tolls`).  With split allocation the dual is
$V/(1 + a\ell')$ under `sending`, which equals
$`\pi_b\,r - \pi_a`$ with $r = (1-(1-a)\ell')/(1+a\ell')$ the
power delivered per MW injected at the sending end: the congestion part
of the price difference with the marginal loss referred to the sending
end [[37]](#ref37), independent of the allocation $a$.

**Analytic loss cap at the rated flow.**  Independently of the mode,
every loss column is bounded by the loss the line can carry at its
rated flow in that direction:

```math
\ell_l^{dir} \;\le\; \max\!\bigl(c_l (\overline{F}_l^{dir})^2,\;
   \mathrm{PWL}_l(\overline{F}_l^{dir})\bigr)
```

Here $\mathrm{PWL}_l$ is the model's own secant ladder with ordered
fill.  It is exact at the breakpoints.  When the flow cap is itself a
breakpoint it reduces to $c_l (\overline{F}_l^{dir})^2$.  Tangent
families use the quadratic, since all tangents lie below it.  Every loss
model is convex and non-decreasing in $|f|$, so the cap never cuts a
physically filled point with $|f| \le \overline{F}$.  What it does cut
is fictitious loss, meaning out-of-order segment fill or an inflated
loss variable under non-positive prices [[33]](#ref33).  Neumann et al.
use the same cap [[35]](#ref35).

**Ordered-fill segment bound.**  The PWL segment columns are flow
segments: segment $k$ on $[b_{k-1}, b_k]$ books the loss
$`c_l (b_{k-1} + b_k)\, s_k`$, so its loss is bounded through its flow
bound.  With `model_options.loss_segment_bound = true` (default) every
segment column — `flowp_seg` / `flown_seg` of the secant modes and the
$|f|$ segments $v_l$ of `tangent_signed_flow` — gets

```math
0 \;\le\; s_k \;\le\; \min\bigl(w_k,\;
   \max(0,\; \overline{F}_l^{dir} - b_{k-1})\bigr),
```

the most it carries in the ordered fill at $|f| \le \overline{F}$, so
segment $k$ books at most
$`c_l (b_{k-1} + b_k)\,\min(w_k, \overline{F} - b_{k-1})^{+}`$ and the segments
together at most the
ordered secant at $\overline{F}$ — the same value as the loss-column cap
above, $c_l \overline{F}^2$ when $\overline{F}$ is a breakpoint (for
`piecewise`, whose segments
carry $f^+ + f^-$, $\overline{F} = \max(\overline{F}^{ab}, \overline{F}^{ba})$).
It is a valid tightening bound: it removes no
physical point and only bites when the segments reach past the flow cap
(a `loss_envelope` above $\overline{F}$, where the last segment used to
be unbounded, or a two-direction circulation).  Like the loss cap it
limits non-physical loss inflation under negative prices; it does not
prevent it.  `loss_segment_bound = false` restores the width-only
bounds.

The cap is tighter than before when a decoupled `loss_envelope` lies
**above** the flow cap.  It was $c_l E_l^2$ and is now the secant value
at $\overline{F}$.  For `tangent_signed_flow` and the shared tangent
layout it is now $c_l \overline{F}^2$ instead of
$c_l \max(\overline{F}, E_l)^2$.  The cap alone does not remove
fictitious loss: below the rated flow only $c^{th}_l$, the overflow
price or SOS2 do that.  With split allocation the relaxation is exact
only while $\tfrac12(\pi_a + \pi_b) > 0$ [[36]](#ref36).  `full` / `sending` add
a second bound that
binds once the line is loaded, $\ell \le (\overline{F} - f)/a$.

**Validation against literature.**  The three modes reproduce the
thermal-limit conventions of the reference tools:

| Mode | Reference convention |
|------|----------------------|
| `flow` | Lossless DC OPF (MATPOWER `rundcopf` [[45]](#ref45), PowerModels `DCPPowerModel` [[46]](#ref46)): no loss term |
| `sending` | Limit at **both** branch ends, so the sending end binds: MATPOWER AC OPF ($\lvert S_f\rvert, \lvert S_t\rvert \le$ `RATE_A`) [[45]](#ref45), PowerModels DCPLL [[34]](#ref34), [[46]](#ref46) and LPAC [[47]](#ref47) |
| `full` | PyPSA $\lvert p\rvert + \psi \le \overline{P}$ [[35]](#ref35) |

The tests pin this.  `test/source/test_pm_case5_asym.cpp` solves
PowerModels' `case5_asym` (`cases/pm_case5_asym`, angle limits widened
to ±30°).  Lossless gtopt matches PowerModels `DCPPowerModel` to
$10^{-6}$ relative.  With piecewise losses, `sending` and the DCPLL
loss side per branch, gtopt converges to the `DCPLLPowerModel` optimum
from above as the segments grow.  `test_line_thermal_limit.cpp` checks
the sending-end identity $`f + a\,\ell = \overline{F}`$ in both
directions under every allocation, and checks that
`flow` = `sending` under `receiver`, $f + \ell = \overline{F}$ under
`full`, cost(`full`) ≥ cost(`sending`) ≥ cost(`flow`), and the thermal-row
duals against finite differences.  `test_ieee738.cpp` checks the
IEEE 738 heat balance [[38]](#ref38) against the Annex B worked examples
and the NREL static ratings (OEDI 6231, DOI
[10.2172/2476805](https://doi.org/10.2172/2476805)).

#### Radial Lines and One-Way Flow (`line_direction_mode`, `Line.flow_direction`)

**Transport graph.** Let $\mathcal{G} = (\mathcal{N}, \mathcal{L}^{\cup})$
be the multigraph of buses and every line active in *some* stage of the
LP being built (AC, DC links, zero-impedance ties and expansion
candidates; self-loops dropped).  Parallel circuits between the same bus
pair form a *corridor*.  A corridor is **radial** when removing all its
circuits disconnects $\mathcal{G}$ (a bridge of the collapsed simple
graph), splitting the island into two sides $`S_a \ni a`$ and $`S_b \ni b`$.
A bridge of $\mathcal{G}$ stays a bridge of every per-stage sub-graph,
and its sides only lose elements there, so everything below holds for
every scenario, stage and block of the LP.

**Injection-sign classes.** Every element in the bus balance is
classified by the sign its injection can take:
*withdraw* (served load $`\ell_d \ge 0`$, electric gas-compressor drive),
*inject* (generator with $`\underline{P}_g \ge 0`$; a generator whose
$`\overline{P}_g`$ is known to be 0 and that is not expandable is ignored)
or *both* (generator with $`\underline{P}_g < 0`$, the charge/discharge
pair of a standalone battery on one bus, an electric node of a carrier
converter).  A side is `empty`, `load` (withdraw only), `gen` (inject
only) or `mixed`.

**Certificate.** Summing the bus balances over $`S_b`$ gives, for every
feasible point without circulation on the corridor,

```math
f^{ab}_{l} - f^{ba}_{l}
\;=\; \sum_{n\in S_b} \Big(\sum_{d} \ell_d - \sum_{g} p_g\Big)
      + \text{losses}(S_b) \qquad (\text{single circuit } l).
```

* $`S_b`$ `load` $\Rightarrow$ the net flow is $\ge 0$: the line is
  **one-way** $a\to b$ ($`S_a`$ `gen` gives the same verdict); symmetric for
  $b\to a$.
* $`S_a`$ or $`S_b`$ `empty`, or both sides `load` (or both `gen`)
  $\Rightarrow$ the only non-circulating flow is 0: the line is a
  **dead end**.
* otherwise (a `mixed` side) the corridor keeps both directions.

A multi-circuit corridor is certified only when every circuit is AC with
$`x_l > 0`$ under an active Kirchhoff formulation: the KVL rows of the
2-cycles force one sign on all circuits.  With an HVDC link or a tie in
parallel a circulation between the circuits is feasible, so the corridor
stays `both` (it is still reported as radial).

**What `structural` changes.** For a one-way line $a\to b$ the reverse
direction is not built: $`\overline{F}^{ba}_l := 0`$, so the `fn`, reverse
loss and reverse segment columns and their rows disappear
(`bidirectional` / `piecewise` / `linear`).  Under `tangent_signed_flow`
the signed flow gets $f \ge 0$, the tangent cuts at $`f_k < 0`$ are
dropped, and without an overflow tier the loss gets the chord on $f$
itself, $`\lambda \le k_\text{loss} \overline{F} f`$ (no $v$ column, no
abs rows; any $L$ by default); with
the opt-in $v$ proxy the two abs rows become one equality
$`\sum_j v_j = f`$, and the SOS2 ladder keeps only the breakpoints with
$f \ge 0$.  A dead-end line is not built at all (no columns, no KVL
participation).  The KVL rows of radial lines are kept: under
`kirchhoff_mode = node_angle` the row $`f_l = (\theta_a - \theta_b)/x_l`$
of a bridge closes no cycle, but with the angle bounds
$`|\theta| \le \theta_{\max}`$ it still caps the flow, so dropping it
would change the model (`cycle_basis` writes no rows for bridges and so
never had that cap).

**Exactness.** The one-way restriction only removes simultaneous
two-way flow ($f^{ab} > 0 \wedge f^{ba} > 0$).  With non-negative losses
and transfer costs such a circulation is never strictly profitable
unless the LP values disposing of energy (negative bus prices,
must-run surplus without spill): then the two-way flow is the
fictitious loss sink discussed in "Loss Thermal Cost $c^{th}$" above,
and removing it is the physical answer.  So `structural` keeps the
optimum of every case without such a sink and can only *raise* the
objective of a case that was using one.  The rise can be large: in the
unit test with a 300 MW must-run unit (100 \$/MWh shortfall price)
feeding 140 MW of load over lossy radial lines, `off` burns the surplus
as two-way loss on the stubs (objective ≈ 32) while `structural` pays
the shortfall (≈ 3520.6).  A case whose cost drops with `off` relative
to `structural` was relying on that sink; check the must-run / spill
modelling rather than reverting the option.

**Guard rails.** Lines referenced by a user constraint or user model
(`line("…")`, `line(all)`, filters), or by a line commitment, are left
untouched.
`off` (default) builds today's LP; `report` only logs the
classification.  `Line.flow_direction = ab | ba` forces a one-way line
(a modelling decision, applied as given even on meshed lines), `both`
opts a line out, `auto` applies the certificate to that line under any
global mode.  `gtopt_check_topology --directions` previews the
classification.

**Reactive direction (LinDistFlow).** Under `network_model = lindistflow`
the same certificate runs on the reactive balance, independently of the
active one (a line can be P-`both` and Q-one-way, or the reverse).  Each
element of a bus's Q balance is classed by the sign of its reactive
*injection* over the phase:

* demand: $`Q = -\rho\,\ell_d`$, $`\ell_d \ge 0`$, with
  $`\rho = q^{\mathrm{load}}/\overline{\ell}`$ (per block) or the
  power-factor ratio: *withdraw* for $`\rho > 0`$, *inject* for
  $`\rho < 0`$;
* capacitor bank $`Q = q^{\mathrm{step}} n\, w`$, $`n, w \ge 0`$:
  *inject*, a reactor ($`q^{\mathrm{step}} < 0`$) *withdraw*;
* generator: a Q column in $`[\underline{Q}, \overline{Q}]`$ (unset =
  $`\mp\infty`$; an inverter capability is symmetric) is *both* when the
  range spans 0, else the sign of the range; a fixed power factor gives
  $`Q = \rho\,p_g`$, the sign of $\rho$ (*both* when
  $`\underline{P}_g < 0`$); unity pf adds nothing;
* bus shunt $`Q = b\,w`$ and line charging $`(b/2)\,w`$ at both ends: the
  sign of $b$ ($`w \ge 0`$); a booked reactive loss (`ldf_qloss_a/b`) is
  a fixed withdrawal of its sign;
* a bus outside the LinDistFlow zone (no Q balance) is *both*; batteries,
  converters and processes have no Q term.

Parallel circuits are never Q-certified (no KVL couples their reactive
flows).  For a certified line `structural` bounds
$`\mathrm{qflow}_l \in [0, \overline{Q}_l]`$ ($a\to b$) or
$`[-\overline{Q}_l, 0]`$, with $`\overline{Q}_l`$ the exact box of its
MVA polygon (`ldf_qflow_bound = rating`; $+\infty$ without a finite
rating), and builds only the matching piece of the reactive-loss split
$`Q = q^+ - q^-`$ (no direction binary).  The Q certificate is off when
an AC correction loop books reactive terms after the build
(`ldf_ac_check = slp`, `ac_check = derate`), and for switchable lines
and the guard-rail lines above.  An explicit `Line.flow_direction` is
P-only.  `report` logs both counts.

#### Dynamic Line Rating through Critical Spans (`Line.dlr`)

A line with a `dlr` object carries a set $\mathcal{K}_l$ of **critical
spans** — the spans whose conductor temperature limits the line
[[9]](#ref9).  One representative span ($|\mathcal{K}_l| = 1$) is
valid and common.  The span set is an input; how it is chosen is a
pre-processing step outside the LP.

**Heat balance.**  For span $k$ and block $b$, with the exogenous
weather of that block (ambient temperature $T_a$, wind speed $V_w$ and
direction, irradiance on the conductor $S$) and the maximum conductor
temperature $T_s$, IEEE Std 738 [[38]](#ref38) gives the steady-state
ampacity from

```math
q_c + q_r \;=\; q_s + I^2\,R(T_s)
```

with, in SI units (conductor diameter $D$, emissivity $\varepsilon$,
absorptivity $\alpha$, air properties $\mu_f, \rho_f, k_f$ at the film
temperature $T_f = (T_s + T_a)/2$ and the span elevation):

```math
q_{c1} = K_\varphi\,(1.01 + 1.35\,Re^{0.52})\,k_f\,(T_s - T_a),\qquad
   q_{c2} = K_\varphi\,0.754\,Re^{0.6}\,k_f\,(T_s - T_a)
```

```math
q_{cn} = 3.645\,\rho_f^{0.5}\,D^{0.75}\,(T_s - T_a)^{1.25},\qquad
   q_c = \max(q_{c1},\, q_{c2},\, q_{cn})
```

```math
q_r = 17.8\,D\,\varepsilon\,\Bigl[\bigl(\tfrac{T_s + 273}{100}\bigr)^4
   {} - \bigl(\tfrac{T_a + 273}{100}\bigr)^4\Bigr],\qquad
   q_s = \alpha\,S\,D
```

where $`Re = D\,\rho_f\,V_w / \mu_f`$ and
$K_\varphi = 1.194 - \cos\varphi + 0.194\cos 2\varphi + 0.368\sin 2\varphi$.
The attack angle between wind and span axis is
$\varphi = \bigl|((\text{dir} - \text{azimuth} + 90) \bmod 180) - 90\bigr|$,
and $\varphi = \varphi_{lw}$ (`low_wind_angle`, default 45°) when
$V_w <$ `low_wind_speed` (default 0.5 m/s; the direction is unreliable).
$R(T)$ is linear: between the 25 °C and 75 °C values (extrapolated
beyond), or $`R(T) = k_{ac}\,R_{20}\,(1 + \alpha_R (T - 20))`$ from the
DC data-sheet form.  $S$ is the global horizontal irradiance used
directly as absorbed flux (`solar_mode = ghi`, conservative; no
sun-geometry model), or $S = 0$ under `solar_mode = none`.  Then

```math
I_{k,b} = \sqrt{\max\!\bigl(0,\; (q_c + q_r - q_s)/R(T_s)\bigr)},
   \qquad
   T_{k,b} = \eta\,\sqrt{3}\,V\,v_{pu}\,\mathrm{pf}\,I_{k,b}\,n_{sub}/1000
```

in MW, with safety factor $\eta$, voltage $V$ [kV] and $n_{sub}$
sub-conductors.  A precomputed per-span MW schedule (`rating`) replaces
$T_{k,b}$ directly and is used verbatim ($\eta$, $v_{pu}$, pf, $n_{sub}$
and $V$ apply only to the IEEE 738 path).  The ratings are per scenario:
SDDP backward apertures (hydrology) reuse their scene's $T_{k,b}$.  When an
emergency temperature is set, the same
computation at $T_s^{e}$ gives $T^{e}_{k,b}$.

Weather is data, so $T_{k,b}$ is a per-block right-hand side: the model
stays an LP.  `model_options.use_line_dlr = false` switches every `dlr`
block off (static `tmax`), and `dlr.use_emergency = false` drops the
emergency tier.

**`span_mode = min` (default).**  The effective rating is

```math
\overline{T}_{l,b} \;=\; \min\Bigl(\min_{k\in\mathcal{K}_l} T_{k,b},\;
   \widehat{F}^{dir}_{l,b}\Bigr)
```

where $\widehat{F}^{dir}_{l,b}$ is the remaining static cap: the min over
the **set** limit fields of the line in that block and direction (an unset
field is $+\infty$, never 0),

```math
\widehat{F}^{dir}_{l,b} \;=\; \min\bigl(F^{flow},\; R,\; O\,[u_b>0],\;
   C,\; E,\; S\bigr)^{dir}_{l,b}
   \qquad \text{(C67)}
```

with $F^{flow}$ the flow limit (`tmax` / `max_flow`, default `capacity`),
$R$ the rating (`max_rating`; the `overload_max_rating` when the overload
band is priced, with $R$ as its threshold), $O$ the outage rating
(`outage_max_rating`, only where `units_out` $u_b > 0$), $C$ the conductor
rating, $E$ the series-equipment rating and $S$ the security limit (B→A:
the `_ba` fields and the magnitudes of the signed `min_*` fields).  An
angle-difference limit `angle_max_deg` $`\bar\delta_l`$ is
$`|\theta_a - \theta_b| \le \bar\delta_l`$ (MATPOWER `ANGMAX`).  With
$`\theta_a - \theta_b = x_{\tau,l} f_l + \varphi_l`$ (§5.6,
$`x_{\tau,l} = \tau_l x_l / V_l^2`$) it enters $`S`$ as
$`\bar\delta_l/|x_{\tau,l}| - \varphi_l/x_{\tau,l}`$ A→B and
$`\bar\delta_l/|x_{\tau,l}| + \varphi_l/x_{\tau,l}`$ B→A.  When the shift
alone exceeds the limit one of the two is negative: that direction is
closed and the row `angle_max` forces the flow the other way.  A
controllable PST gets, per block, the row

```math
-\frac{\bar\delta_l}{|x_{\tau,l}|} \;\le\;
  f_l + \frac{\alpha_l}{x_{\tau,l}} \;\le\;
  \frac{\bar\delta_l}{|x_{\tau,l}|} \qquad (\mathrm{angle\_max}),
```

and the cap $`(\bar\delta_l + \max|\alpha_l|)/|x_{\tau,l}|`$ in $`S`$.  A
line without a KVL row keeps $`\bar\delta_l/|x_{\tau,l}|`$ both ways.  Under
`limit_mode = replace` the DLR rating is the conductor's thermal capacity
and replaces $C$ (without a conductor rating, an explicit `replace`
replaces $R$).  Under `min` every set part applies.  Unset, the mode is
`replace` on lines with a conductor rating and `min` otherwise, which is
the historical $\min(\texttt{tmax}, T)$.  When no field is set, the stage
DLR envelope stands in for $\widehat{F}$.  Under `replace` the static
normal rating `tmax_normal` is replaced too, and the overload band uses
the DLR normal rating.  All parts bound the same loaded quantity, so one
bound or row per direction suffices.  The binding part is identified by
value (ties: conductor/DLR, rating, outage, equipment, security, flow),
and the dual of that bound or row is reported as `<part>{p,n}_dual`.
On lines with such fields the loss geometry uses the stage maximum of
$\widehat{F}$, and the block value enters only as that bound or RHS, so
the dual is not split with the segment bounds.

$\overline{T}$ is applied exactly where $\overline{F}^{dir}$ is applied:
as the flow column bound under `flow` (and as `linear`'s
$\overline{T}/(1+a\lambda)$), and in the `thermalp` / `thermaln` rows
under `sending` / `full`.  The argmin span
$k^\*\_b$ is recorded.  With an emergency tier and a positive
`overload_penalty` in the block, the hard cap is
$\min_k T^e\_{k,b}$ and $\min_k T\_{k,b}$ becomes the normal threshold
$F^n$ of the overload band above (slack bound per
`overload_slack_bound`, default $`\min(T^e - T,\; 1.5\,T)`$).

**`span_mode = rows`.**  One row pair per span and block,

```math
f_l^{dir} + a_l\,\ell_l^{dir} \;\le\; T_{k,b}
   \qquad k \in \mathcal{K}_l,\; dir \in \{ab, ba\}
```

with the same per-loss-mode left-hand side as the thermal rows (signed
flow, segments, $(1+a\lambda) f$, …).  At build time a span with
$T_{k,b} > \overline{T}_{l,b}$ is **dominated** in that block and its
row is dropped (ties are kept), so the LP is the `min` LP plus at most
the tied rows, and both modes have the same optimum.  Spans that are
never critical are logged.

**Thermal-limit mode.**  In both span modes, both directions, the
emergency tier and for precomputed ratings, $T$ caps the same loaded
quantity as the static `tmax`: $|f| \le T$ under `flow`,
$`|f| + a_l\,\ell \le T`$ under `sending` ($a_l$ the sending-bus loss
share) and $|f| + \ell \le T$ under `full` ($a_l = 1$).  Under `flow`
the DLR adds no row in `min` mode; under `sending` / `full` it only
lowers the RHS of the existing thermal rows.  The flow-only DLR is
`line_thermal_limit_mode = flow`.

**Loss envelope.**  The per-block DLR rating never drives the loss PWL:
the segments keep the static `tmax` (or `capacity`, or `loss_envelope`)
envelope.  Without any of them the stage envelope
$`1.05\,\max_b \min_k T^{(e)}_{k,b}`$ stands in as the static cap and
loss range, so the loss geometry is block-independent and identical in
both span modes.  Under `limit_mode = replace` (non-expandable lines)
the range is the larger of the static limit maximum (over all set fields)
and that stage envelope, so flow above the static rating keeps its loss
curve.

**Duals.**  `Line/span_thermal_dual` reports $\partial z/\partial T_{k,b}$
per span (keyed by span uid).  In `min` mode it is the dual of the
effective cap attributed to $k^*_b$: the thermal row dual, or the flow
reduced cost divided by its limit coefficient while the column sits at
the DLR bound.  In `rows` mode it is the span row duals.  The
overload-band row dual (emergency tier) is added to the normal-tier
argmin span in both modes.  The sum over spans is the same in both
modes; with ties, `rows` may split it between the tied spans.

### 5.6 Kirchhoff Voltage Law (DC OPF)

When `use_kirchhoff = true` and `use_single_bus = false`, voltage angle
variables $\theta_n$ are introduced and DC power flow constraints enforce
Kirchhoff's Voltage Law on each line $l$ connecting bus $a$ to bus $b$
[[11]](#ref11) [[12]](#ref12):

$$
\frac{\theta_{a,s,t,b} - \theta_{b,s,t,b}}{X_l / V^2} = f_{l,s,t,b}^{+} - f_{l,s,t,b}^{-}
$$

> **Unit convention** (#968): $V^2$ is the impedance base of
> the line, and $x_\tau = \tau X_l/V^2$ is in rad/MW, so $\theta$, the
> phase shift $\varphi_l$ and `angle_max_deg` are in rad:
>
> | Mode | $V^2$ | $X_l$, $R_l$ |
> |------|-------|--------------|
> | **Physical** (`voltage` in kV) | kV² | Ω (kV² = Ω·MW) |
> | **Per-unit, declared** (`line_impedance_units = "pu"`, `voltage` omitted) | $S_\text{base}$ [MVA] | p.u. on $S_\text{base}$ |
> | **Per-unit, undeclared** (default, `voltage` omitted) | 1 | p.u. on 1 MVA, i.e. $X_l$ = $x_\tau$ [rad/MW] |
>
> $S_\text{base}$ is `model_options.ac_check_base_mva` (default
> 100 MVA), the base the AC check and AC-OPF already use.  The same
> $V^2$ divides the loss ($\ell = R_l f^2/V^2$) and gives the angle cap
> of `angle_max_deg` ($\lvert f + \varphi_l/x_\tau \rvert \le V^2 \delta/(\tau \lvert X_l \rvert)$,
> $\delta$ in rad).  The phase shift $\varphi_l$ is never scaled.  The
> zero-impedance tie floor and the DC-link classification read $X_l$
> with $V = 1$ on a line without voltage in both per-unit modes.  The
> three modes are a pure rescaling of one another: the same physical
> network written in any of them has the same optimum, flows and phase
> shifter effect.  Undeclared, p.u. values on 100 MVA without voltage
> are read as 100× larger impedances (the PST and the angle cap then
> act 100× weaker, the loss is 100× larger): declare
> `line_impedance_units = "pu"` for such data, or divide $X_l$, $R_l$ by
> $S_\text{base}$.
>
> Mixing conventions (e.g. $V = 220$ kV with $X = 0.01$ p.u.) produces
> an enormous susceptance and will cause numerical issues.
> See [[17]](#ref17) for an example of automatic per-unit conversion.

In the implementation, this is scaled by $\sigma_\theta$ for numerical
stability. Defining the scaled susceptance:

$$
\chi_l = \sigma_\theta \cdot \frac{X_l}{V^2}
$$

the constraint becomes:

```math
-\theta_{a,s,t,b} + \theta_{b,s,t,b} + \chi_l \, f_{l,s,t,b}^{+} - \chi_l \, f_{l,s,t,b}^{-} = 0
\qquad \forall \; l, s, t, b
```

The `node_angle` row is stored in rad (coefficients $\pm 1$ on
$\theta$, $x_\tau$ on $f$) with row scale $1/\sigma_\theta$, the same
row scale as the `cycle_basis` rows: the LP coefficients are $\pm 1$
on $\theta^{\text{LP}}$ and $\chi_l \approx 1/3$ on the median line's
flow, whatever the impedance base, and the row dual reads back in
USD/rad.  This row scale is `lp_matrix_options.kvl_theta_row_scale`; unset,
it is on only under `line_impedance_units = "pu"` (rows with
$x_\tau = X/S_\text{base}$), otherwise the natural row (scale 1) is
kept.  It changes numerics only, not the optimum.

#### Transformer and Phase-Shifting Transformer Model

A **tap-changing transformer** or **phase-shifting transformer (PST)** extends
the standard Kirchhoff constraint with two additional parameters:

- **Off-nominal tap ratio** $\tau_l$ (JSON field `tap_ratio`, default 1.0):
  scales the effective susceptance by $1/\tau_l$, so the line carries less
  (or more) power for the same angle difference.
- **Phase-shift angle** $\varphi_l$ (JSON field `phase_shift_deg`, default
  0°, converted internally to radians): shifts the right-hand side of the
  equality constraint, enabling direct control of power flow through the PST.

The generalized Kirchhoff constraint for a transformer branch is:

```math
-\theta_{a,s,t,b} + \theta_{b,s,t,b} +
(\tau_l \, \chi_l) \, f_{l,s,t,b}^{+} -
(\tau_l \, \chi_l) \, f_{l,s,t,b}^{-}
= -\sigma_\theta \cdot \varphi_{l,\text{rad}}
\qquad \forall \; l, s, t, b
```

where $\varphi_{l,\text{rad}} = \varphi_l \cdot \pi / 180$.

When $\tau_l = 1$ and $\varphi_l = 0$ the expression reduces to the standard
line constraint above. The parameters support per-stage schedules (scalar,
inline array, or Parquet filename) — useful for OLTC (on-load tap changer)
models where the tap position can vary across planning stages.

##### Controllable phase shifter (`phase_shift_mode = "controllable"`)

A controllable PST makes the angle a per-block decision
$`\alpha_{l,s,t,b}`$ [degrees] (column `Line.phase_shift_angle`) that
replaces the fixed $`\varphi_l`$, within the per-stage range
$`[\underline{\alpha}_{l,t}, \overline{\alpha}_{l,t}]`$
(`phase_shift_min_deg`, `phase_shift_max_deg`):

```math
-\theta_{a,s,t,b} + \theta_{b,s,t,b} +
(\tau_l \, \chi_l) \left(f_{l,s,t,b}^{+} - f_{l,s,t,b}^{-}\right)
+ \sigma_\theta \, \tfrac{\pi}{180} \, \alpha_{l,s,t,b} = 0,
\qquad
\underline{\alpha}_{l,t} \le \alpha_{l,s,t,b} \le \overline{\alpha}_{l,t}
```

so $`f_l = (\theta_a - \theta_b - \alpha_l)/x_l`$ (a positive angle reduces
the a→b flow, as `phase_shift_deg` does).  In `cycle_basis` mode the
column enters every loop row through the line with the loop orientation,
$`\sum_{e \in C} o_{e,C}\,(x_{\tau,e} f_e + \tfrac{\pi}{180}\alpha_e) = -\sum_{e \in C,\,\text{fixed}} o_{e,C}\,\varphi_{e,\text{rad}}`$,
and the
big-M bounds of disjunctive loop / candidate rows count
$`\max(|\underline{\alpha}|, |\overline{\alpha}|)`$ where a fixed shift
counts $`|\varphi|`$.  The reduced cost of $`\alpha`$ is the marginal value
of the angle range (\$/(deg·h), zero inside the range).  An optional tie-breaker
$`c^\alpha_l \, \omega_{s,t,b} \, |\alpha_{l,s,t,b}|`$ (`phase_shift_cost`, default none) uses one column
$`a \ge \pm\alpha`$.  The losses are unchanged; $`\alpha`$ is never an SDDP
state.  A controllable PST may be switchable (`LineCommitment`, OTS) or an
expansion candidate: in the KVL big-M disjunction (§ "Kirchhoff KVL big-M
disjunction") the angle column stays in the gated row,

```math
-\theta_a + \theta_b + x_\tau f_{l,s,t,b} + \tfrac{\pi}{180}\alpha_{l,s,t,b}
+ M_l u_{l,s,t,b} \le M_l,
\qquad
-\theta_a + \theta_b + x_\tau f_{l,s,t,b} + \tfrac{\pi}{180}\alpha_{l,s,t,b}
- M_l u_{l,s,t,b} \ge -M_l,
```

with

```math
M_l = 2\theta_{\max} + \tfrac{\pi}{180}\max(|\underline{\alpha}_{l,t}|, |\overline{\alpha}_{l,t}|)
```

(the fixed $`|\varphi_l|`$ term is 0 for a controllable PST); the shortest-path bound adds the same angle range, and
the candidate rewrite of `node_angle` rows adds it to both its $`M`$ and
its span.  At $`u = 0`$ the angle column is free inside its range and the
flow is 0.  Validation warns when no DC KVL row exists.
Literature check: `cases/pst_3bus` (Kirschen & Strbac 2004, §6.3.2, with
a PST added on line 1–2).

To model a transformer element in the JSON input, set `"type": "transformer"`
on the line entry (optional tag used by the `pp2gtopt` converter and for
documentation purposes):

```json
{
  "uid": 5, "name": "T1_2_5",
  "type": "transformer",
  "bus_a": 2, "bus_b": 5,
  "voltage": 220.0,
  "reactance": 0.0625,
  "tmax_ab": 150.0, "tmax_ba": 150.0,
  "tap_ratio": 1.05
}
```

#### DC Links and Zero-Impedance Ties

A line's `reactance` field selects one of three KVL treatments:

| `reactance` | `tiny_reactance_mode = tie` (default) | `tiny_reactance_mode = dc` (legacy) |
|-------------|---------------------------------------|-------------------------------------|
| absent / unset | DC link (no KVL row) | DC link (no KVL row) |
| $X_l = 0$ or $\lvert X_l / V^2 \rvert < \epsilon_X$ | zero-impedance tie | DC link (no KVL row) |
| $\lvert X_l / V^2 \rvert \ge \epsilon_X$ | regular KVL row (above) | regular KVL row (above) |

where $\epsilon_X = \epsilon_X(k)$ is the effective zero-impedance floor
of the line's voltage level $k$

```math
\epsilon_X(k) = \max\bigl(\epsilon_X^{\text{abs}},\;
   \rho_X \cdot \operatorname{median}_{l \in L_k,\, X_l \neq 0}
   \lvert X_l / V_l^2 \rvert\bigr),
```

where $L_k$ is the set of lines of voltage level $k$ (the line
`voltage`, $1$ when unset) and a line of level $k$ is a tie below
$`\epsilon_X(k)`$ (`model_options.tiny_reactance_rel_scope =
"voltage_level"`, default; `"global"`, the legacy rule, takes one median
over every line), with $\epsilon_X^{\text{abs}}$ =
`model_options.dc_line_reactance_threshold` (default $10^{-6}$ p.u.)
and $\rho_X$ = `model_options.tiny_reactance_rel_threshold` (default $0.01$; $0$
restores the absolute-only floor).  The relative term is independent of
the unit system (per-unit, Ω/kV, or the PLEXOS $V = \sqrt{S_\text{base}}$
convention) and catches placeholder reactances that sit at the absolute
floor (PLEXOS generator-connection links with $X = 10^{-4}$ p.u.,
$\chi = 10^{-6}$).  Tying a line whose $\chi_l$ is $\rho_X$ of the
median shifts the flow split of a parallel path of median impedance by
at most $\approx \rho_X$.

*Why per voltage level.*  The per-unit impedance of a line class scales
with its voltage: on a distribution feeder the LV service drops and the
transformers sit two decades above the MV sections, so a pooled median
is set by the most numerous class.  On a SMART-DS feeder (1,552 LV lines
at $`\lvert X/V^2\rvert \approx 4 \cdot 10^{-2}`$, 802 lines at
12.47 kV) the pooled floor is $`3.6 \cdot 10^{-4}`$ and ties real MV
sections, dropping their $R$ and $X$ (AC losses 189 kW instead of
387 kW).  The bound that justifies $\rho_X$ concerns the paths a tie
actually parallels, and those are of its own voltage level, so the
median is taken per level.  A fixed per-unit floor was the other
option, but it is not independent of the unit system, which is what
the relative term is for.  On single-voltage data (per unit, PLEXOS)
both rules coincide, and on the CEN/PLP, COES and PET cases they tie
the same lines.  The per-level floors travel in
`model_options.tie_floor_levels` (derived at validation, not an input),
read by every consumer: KVL rows, islands, AC check, $\theta$ scaling.

Setting both floors to $0$ leaves only explicit
$X_l = 0$ as ties.  HVDC links and PLP DC lines are emitted **without**
`reactance`.

A **zero-impedance tie** is the $X_l \to 0$ limit of the transformer
constraint: the flow term vanishes (the tap ratio $\tau_l$ multiplies
$\chi_l$ and is therefore irrelevant) while the phase shift is kept,

```math
-\theta_{a,s,t,b} + \theta_{b,s,t,b}
= -\sigma_\theta \cdot \varphi_{l,\text{rad}}
\qquad \forall \; s, t, b,
```

so the two bus angles are forced equal (up to $\varphi_l$).  The flow
$f_{l,s,t,b}^{\pm}$ remains a free variable bounded by the line's
`tmax_ab` / `tmax_ba`, still enters both bus balances and is reported
in the output: it is set by the bus balances.  No coefficient derived
from $X_l$ reaches the matrix, and a tie is excluded from the
`scale_theta` median, the `theta_max` sum and the $\chi$ spread check
(a system whose lines are all ties keeps the default
$\sigma_\theta = 1$).  A tie's resistance is as degenerate as its
reactance: by default (`model_options.tie_line_losses = false`) the tie
is lossless — no loss column, segment or link row is built for it;
`tie_line_losses = true` keeps its loss model (legacy).  In
`cycle_basis` mode the tie is a cycle edge with coefficient $0$: it
closes loops and contributes only $\varepsilon_l \varphi_l$ to the
cycle right-hand side.  A cycle made only of ties degenerates to
$0 = \sum \varepsilon_l \varphi_l$ and is dropped (with a warning when
the net phase shift is nonzero).  A single tie in a loop with
normal lines, ties in series and a tie in parallel with a normal line
reproduce the $X \to 0$ flows exactly.  Ties join their buses for island
detection and reference-angle pinning, like any AC line.  A tie between
two buses whose `reference_theta` values cannot satisfy the row is
infeasible; the line then falls back to a DC link with a warning.

The legacy `dc` treatment drops the KVL row, so the LP may open an
arbitrary angle difference across a physically near-zero-impedance
branch and use it as a free phase shifter, distorting loop flows and
nodal prices.

##### Cycles of zero-impedance ties

A loop made only of ties (two parallel ties, a triangle of ties, ...)
has no flow term in any KVL row, so a circulating flow around it costs
nothing and changes nothing else: the LP is degenerate along it, and
the solver's vertex may report flows up to the ties' ratings in
opposite directions (#1035: 9,999 MW each way on a double
tie) with the objective and the duals unchanged.  The same holds for
the LinDistFlow ties (§5.6 bis), on $`P_\ell`$ and $`Q_\ell`$.

Under `model_options.tie_cycle_mode = "split"` (default), per stage the
ties that circulate for free — built, lossless (one signed flow
column), neither expansion candidates nor switchable, with symmetric
flow bounds $`[-w_e, w_e]`$ in every block — form the tie subgraph
$`\mathcal{T}_t`$; it is the tie set the AC check merges
(`acpf::is_lp_tie`).  Each fundamental cycle $`C`$ of
$`\mathcal{T}_t`$ (BFS spanning forest, as in `cycle_basis`) gets one
row per block

```math
\sum_{e \in C} \varepsilon_e \, \frac{w_{\min,C}}{w_{e,b}} \, f_{e,s,t,b}
= 0
\qquad \forall \; s, t, b,
```

$`\varepsilon_e = \pm 1`$ the traversal sign, $`w_{e,b}`$ the tie's
rating (its flow bound) at block $`b`$ and $`w_{\min,C}`$ the smallest
one of the cycle (normalisation); equal weights when a rating is
unbounded, no row at a block where one is zero (the rest of the cycle is
then a path).  LinDistFlow ties get the same row on $`Q_\ell`$.  Rows
and balances together fix the tie flows uniquely: they are the flows
of a network whose impedances are $`\propto 1/w_e`$.  Parallel ties
share a transfer in proportion to their ratings (equal ratings: equal
shares), so their summed rating stays available and the feasible set
of bus injections is unchanged; on a loop of ties between different
buses the split can bind earlier than a free circulation when a tie
rating binds.  Bus angles, balances and duals are those of `keep`;
the cost is one row per tie cycle and block.  The phase shifts play no
part: the flows of a tie have no KVL term.  The AC check reports the
loop ties of a merged bus with the same rule
(`acpf::merged_tie_flows` with the ratings).

`tie_cycle_mode = "keep"` leaves the LP as before and warns once with
the list of tie cycles.

#### Reference Bus

One bus is designated as the **reference bus** with a fixed voltage angle:

```math
\theta_{n^{\text{ref}},s,t,b} = \theta^{\text{ref}} \cdot \sigma_\theta
\qquad \forall \; s, t, b
```

typically $\theta^{\text{ref}} = 0$.

#### Voltage Angle Bounds

For non-reference buses:

```math
-\theta_{\max} \, \sigma_\theta \;\leq\; \theta_{n,s,t,b} \;\leq\; \theta_{\max} \, \sigma_\theta
\qquad \forall \; n \neq n^{\text{ref}},\; s, t, b
```

Unless set (`model_options.theta_max`), the bound is derived so that it
never caps a line flow:

```math
\theta_{\max} = \sum_l \overline{F}_l \, \lvert x_{\tau,l} \rvert
```

(each term at most $`10^3`$ rad, the sum in $`[2\pi, 10^5]`$).  A line
with no flow cap, or a placeholder cap $`\ge 9999`$ MW, contributes $`E \, x_{\tau,l}`$ with the physical range
$`E`$ of the unrated-line loss envelope above (from the planning data;
unknown, e.g. a file schedule: the per-line ceiling), so an unrated line
never gets the fictitious cap $`2\pi / x_{\tau,l}`$ of the $`2\pi`$
floor (#970).

#### Enabling Conditions

Kirchhoff constraints are added when **all** of:
- `use_kirchhoff = true` (default)
- `use_single_bus = false` (default)
- The system has more than `kirchhoff_threshold` buses (default 0)
- Line has a defined `reactance` value (a zero or sub-threshold value
  yields a zero-impedance tie, see above; an absent value a DC link)

#### Loop-Flow (Cycle-Basis) Form

With `kirchhoff_mode = cycle_basis` the angles are
eliminated: for every fundamental cycle $C$ of the in-service network
(BFS spanning tree, one cycle per co-tree edge) one row per block

```math
\sum_{l \in C} o_{l,C} \, \chi_l \left(f_{l,s,t,b}^{+} - f_{l,s,t,b}^{-}\right)
= -\sum_{l \in C} o_{l,C} \, \sigma_\theta \, \varphi_{l,\text{rad}}
```

with $o_{l,C} = \pm 1$ the orientation of line $l$ around $C$.  The
basis is built per stage on the lines in service; a block in which a
line is out (`Line.in_service = 0`) gets a basis rebuilt on its own
surviving lines (blocks sharing the same outage set share one rebuild),
so every loop that survives the outage keeps its KVL row.  (Before
2026-11 a block outage simply dropped the base cycles through the line,
losing the loops that only exist through other cycles' combination.)

<a id="scenario-line-outage"></a>
**Scenario-dependent outages.**  `Line.scenario_in_service`
$`a_{l,s,t,b} \in \{0, 1\}`$ opens a line in one scenario only.  The
line is in service in $(s, t, b)$ iff
$`a^{\text{TB}}_{l,t,b} \cdot a_{l,s,t,b} = 1`$ (`in_service` times
`scenario_in_service`, both default 1).  An open $(s, t, b)$ emits no
flow column, so no capacity, loss, balance, KVL (node-angle row or
cycle of the per-scenario basis) or LinDistFlow (reactive flow,
voltage drop) term: the scenario's network is exactly the network
without the line.  Expansion columns are per stage and shared by all
scenarios, so a stochastic run with per-scenario outages is a
two-stage problem whose second stage, for a fixed investment,
decomposes into the deterministic runs of each outage set.  A zero
rating (`tmax = 0`, or a DLR rating of zero) is **not** an outage: it
keeps the KVL row with $f = 0$, which pins $\theta_a - \theta_b = \varphi$
and blocks every parallel path through the loop.

#### Optimal Transmission Switching

When a `LineCommitment` row references a line, the line becomes a
**switching candidate**: an additional binary
$u_{l,s,t,b} \in \lbrace 0, 1\rbrace$ is introduced that opens (0) or closes
(1) the breaker dynamically at solve time
[[Fisher2008]](https://doi.org/10.1109/TPWRS.2008.926411).

**Capacity gating** (always emitted, both Kirchhoff and transport
modes; v0):

```math
-\overline{F}_l^{ba} \, u_{l,s,t,b}
\;\leq\; f_{l,s,t,b} \;\leq\;
\overline{F}_l^{ab} \, u_{l,s,t,b}
\qquad \forall \; s, t, b \qquad \text{(C66)}
```

so $u_{l,s,t,b} = 0$ forces $f_{l,s,t,b} = 0$ — the line carries
no flow.

**Loss-column gating (channel E).**  The capacity rows above gate
only the *flow* columns; a loss column (§5.5) is bounded solely by
its own physical cap, so an OFFLINE line under a negative bus-dual
pair-sum could still book loss up to that cap and act as a full-size
energy sink.  Each loss column is therefore gated with the same
capacity pattern:

```math
\ell_{l,s,t,b} \;-\; \overline{\ell}_l \, u_{l,s,t,b} \;\leq\; 0
\qquad \forall \; s, t, b,
```

named `loss_gate_p` / `loss_gate_n` for the per-direction (or
shared/tangent) loss columns, where $\overline{\ell}\_l$ is the loss
column's own finite physical upper bound.  At $u\_{l,s,t,b} = 1$ the
row duplicates the column bound (non-binding); at $u\_{l,s,t,b} = 0$
it pins $\ell\_{l,s,t,b} = 0$.  With $\ell$ pinned the
`tangent_signed_flow` abs-flow proxy $v_l$ needs no gate of its own:
it feeds only the (now slack) chord row, never a bus balance, so any
residual value is cost-free degenerate freedom.  Modes whose loss
columns are already zeroed transitively (`bidirectional` / uniform
equality chains) get a redundant but harmless row; columns that are
vestigial (lossless) or unbounded are skipped.

> **`piecewise_direct` transfer cost.**  Each of the $K$ per-direction
> segment columns carries the full per-MWh cost $c_l$ (`tcost`), so with
> $\sum_k \text{seg}_k = |f|$ the charged cost is $`c_l\,|f|`$, as in every
> other loss mode (it was $c_l |f| / K$ before the fix).
<!-- source: source/line_losses.cpp (add_direct_direction) -->

> **`piecewise_direct` caveat.**  This mode carries flow only in
> per-direction segment columns (no $f^+ / f^-$ aggregator), so
> `LineCommitment` cannot yet gate it — the breaker instruction would
> be silently ignored.  `LineCommitmentLP` emits a one-shot warning
> naming the gateable alternatives (`piecewise` / `bidirectional` /
> `tangent_signed_flow`); segment-column gating is a follow-up.

**Kirchhoff KVL big-M disjunction** (v0.5; emitted only in
`KirchhoffMode::node_angle`).  The existing equality KVL row
$f = b^{\text{eff}}_l (\theta_a - \theta_b - \varphi_l)$ is
rewritten in place as the upper-side inequality

```math
-\theta_a + \theta_b + x_\tau \, f_{l,s,t,b} + M_l \, u_{l,s,t,b}
\;\leq\; M_l - \varphi_l
```

and a new row is added for the lower-side:

```math
-\theta_a + \theta_b + x_\tau \, f_{l,s,t,b} - M_l \, u_{l,s,t,b}
\;\geq\; -M_l - \varphi_l.
```

At $u_{l,s,t,b} = 1$ both inequalities collapse to the original
equality.  At $u_{l,s,t,b} = 0$ they simultaneously slack, freeing
$\theta_a, \theta_b$ to take any values in
$[-\theta_{\max}, +\theta_{\max}]$ — i.e. the two bus angles
**decouple** exactly like the physics of an opened breaker.

The big-M parameter $M_l$ defaults to

```math
M_l = 2 \, \theta_{\max} + |\varphi_l|
```

(Fisher 2008 baseline refined for the phase-shift offset), loose by
design.  Under `model_options.kvl_big_m_mode = shortest_path` (default)
it is lowered to the existing-path bound

```math
M_l = \min\Bigl(2\,\theta_{\max} + |\varphi_l|,\;
  P_l\Bigr),\qquad
P_l = \min_{P:\,a \to b} \sum_{e \in P}
  \bigl(|x_{\tau,e}|\,\overline{F}_e + |\varphi_e|\bigr) + |\varphi_l| ,
```

the shortest path between the line ends over the **always-on** existing
lines (no `LineCommitment` lines, no candidates, in service in every
block of the stage, finite flow bound $`\overline{F}_e`$);
$`P_l = +\infty`$ when no such path exists.  At any operating point the
always-on lines obey KVL, so along every always-on path $P$
$`|\theta_a - \theta_b| \le \sum_{e \in P} (|x_{\tau,e}|\,|f_e| + |\varphi_e|)`$
and $P_l$ never cuts off a feasible point: the rule of Binato, Pereira and
Granville for new rights-of-way [[Binato2001]](https://doi.org/10.1109/59.918292)
(also [[Bahiense2001]](https://doi.org/10.1109/59.932295)), which
Fattahi, Lavaei and Atamtürk use for switching
[[Fattahi2019]](https://doi.org/10.1109/TPWRS.2018.2867999); finding the
smallest valid $M_l$ is NP-hard [[Fattahi2019]](https://doi.org/10.1109/TPWRS.2018.2867999).
`per_cycle` and `global_theta` keep $2\theta_{\max} + |\varphi_l|$.
`LineCommitment.kvl_big_m` overrides per line (no tightening), serving
as the write-back target for the v1 iterative-tightening pre-solve
[[Pineda2024]](https://doi.org/10.1016/j.epsr.2024.110620).

**Cycle-basis disjunction (v1).**  In `kirchhoff_mode = cycle_basis`
(opt-in; the default is `node_angle`) KVL is enforced as one equality per
fundamental cycle $C$ (see `source/kirchhoff_cycle_basis.cpp`), so a single
switched-off line $l \in C$ invalidates every cycle through it.
`add_kvl_rows` checks each cycle row for switchable lines and, when
any are present, replaces the equality with the disjunctive form

```math
-\!\!\sum_{l \in C \cap \text{switchable}}\!\!
\bigl(1 - u_l\bigr) \, M_{C,l}
\;\leq\;
\sum_{e \in C} \text{sign}_e \,
\bigl(x_{\tau,e} \, f_e + \varphi_e\bigr)
\;\leq\;
\sum_{l \in C \cap \text{switchable}}\!\!
\bigl(1 - u_l\bigr) \, M_{C,l}
```

The row is in rad; it is stored with row scale $1/\sigma_\theta$
(`SparseRow::scale`), so the LP row is the physical row times
$\sigma_\theta$ = `scale_theta` (the node-angle coefficient magnitude)
and its dual reads back in $/rad independently of `scale_theta`.  With
`lp_matrix_options.kvl_row_scale` the row is also post-scaled like a
node-angle KVL row, with the cycle's largest $x_{\tau,e}$.

Big-M per cycle, block and switchable line
(`model_options.kvl_big_m_mode`):

```math
\mathtt{per\_cycle}\text{:}\quad
M_{C,l} \;=\; \sum_{e \in C,\, e \neq l} |x_{\tau,e}| \, F_e
\;+\; \Bigl|\sum_{e \in C} \text{sign}_e \, \varphi_e\Bigr| ,
\qquad
\mathtt{global\_theta}\text{:}\quad
M_{C,l} \;=\; 2 \theta_{\max} \, |C| \;+\; \sum_{e \in C} |\varphi_e| ,
```

and $`\mathtt{shortest\_path}`$ (default)
$`M_{C,l} = \min(M^{\mathtt{per\_cycle}}_{C,l},\, P_l)`$ with $P_l$ the
always-on existing-path bound of the node-angle disjunction above.  At a
physical operating point an open line $l$ adds
$\text{sign}_l(\varphi_l - \Delta\theta_l)$ to the cycle deviation, and
$|\Delta\theta_l| + |\varphi_l| \le P_l$, so the per-line sum stays a
valid slack when several lines of the cycle are open.

with $F_e$ the bound of the flow columns of edge $e$ at the block
(`candidate::line_flow_bound`, capped by an expansion capacity).  An
open line carries $f_l = 0$, so the `per_cycle` value bounds the
deviation exactly from the cycle's own voltage drops; it falls back to
the `global_theta` value when some $F_e$ is unbounded.  `global_theta`
(legacy) uses the global $\theta_{\max}$ (the sum over all lines of
$x_\tau \cdot \text{tmax}$): on a 118-bus case $M \approx 10^{6..7}$
against $O(1)$ flow coefficients, which after equilibration sinks the
flow terms below the feasibility tolerance.  `LineCommitment.kvl_big_m`
[rad] caps $M_{C,l}$ in every mode.

When every switchable line in the cycle is closed
($`u_l = 1\;\forall\, l \in C \cap \text{switchable}`$) the slack collapses to
zero and
both inequalities reduce to the original equality.  Any open line
($u_l = 0$) widens the slack by $M_{C,l}$, decoupling the
cycle through that branch.  Validation now accepts every combination
(`node_angle`, `cycle_basis`, transport mode) × `LineCommitment`.

**Switchable lines stay out of the spanning tree.**  Like candidate
lines, switchable lines enter the spanning tree last (union-find, firm
lines first).  A switchable line joined to the grid by firm lines is
then a co-tree edge and lies in exactly one fundamental cycle, its own;
the other fundamental cycles do not contain it and still span the loops
of the network without it, so opening it relaxes no other loop.  A
switchable TREE edge would lie in several cycles, and relaxing all of
them also drops the loops their sum closes without the line: before
2026-11 an open line at the BFS root left such loops free (a 4-bus case
dispatched 1500 instead of 7575, and IEEE 14 OTS solutions broke KVL by
up to 5 MW·x).  A switchable tree edge that lies in exactly one cycle is
exact too.  When a switchable line still lies in more than one cycle (no
firm path closes a loop around it), `cycle_basis` cannot keep its loops
exact and the build switches to `node_angle` with a warning.

**Method gate.**  OTS is **strictly** rejected when
`method ∈ {sddp, cascade}` because Benders cuts on a mixed-integer
subproblem are unsound (the cost-to-go function loses convexity)
[[Zou2019]](https://doi.org/10.1007/s10107-018-1249-5).  A future
SDDiP-style relaxation (Lagrangian cuts) would lift the
restriction.

**Chronological-stage gate.**  Like `Commitment` for generators,
OTS is enforced only on chronological stages; on duration-weighted
representative blocks the binary has no cross-block meaning and is
silently skipped.

<a id="energised-hour-cost-psps"></a>
**Energised-hour cost (PSPS).**  `LineCommitment.status_cost`
$c^{\text{on}}_{l,s,t,b}$ [\$/h], indexed by scenario, stage and block,
prices every hour the breaker stays closed:

```math
\min \;\ldots + \sum_{s,t,b} \pi_s\, \delta_t\, \Delta_b\,
c^{\text{on}}_{l,s,t,b}\, u_{l,s,t,b}
```

($\pi_s$ scenario probability, $\delta_t$ discount, $\Delta_b$ block
duration — the weighting of any energy cost).  With $c^{\text{on}}$ set
to a monetised wildfire ignition risk the LP performs an endogenous
public safety power shutoff (PSPS): a line opens exactly when its risk
price exceeds the value of the load it keeps served, priced at
`demand_fail_cost` / `Demand.fcost`.  On a single radial feeder
carrying load $D$ with free supply, the line opens iff
$c^{\text{on}} > \text{VOLL}\cdot D$.  This reproduces the optimal power
shutoff (OPS) of Rhodes, Ntaimo and Roald
[[Rhodes2021]](https://doi.org/10.1109/TPWRS.2020.3046796),
$`\max\,(1-\alpha)\sum_d x_d w_d D_d - \alpha\sum_e R_e z_e`$, after
division by $\alpha$: $c^{\text{on}}_l = K R_l$ and a served-load value
$K(1-\alpha)/\alpha$ per unit of $w_d D_d$, for any price scale $K$.
Generator and bus risks map to `Commitment.noload_cost` and to integer
`DecisionVariable`s linked by `UserConstraint`s ($z_i \ge z_l, z_g$,
$x_d \le z_i$); `tools/psps_ops_benchmark.py` builds the full OPS and
checks it against the reference implementation's published optima.
Unset or zero leaves the LP unchanged; negative values are rejected.

**u/v/w decomposition (v1.1).**  When the user sets
`LineCommitment.startup_cost` and/or `shutdown_cost` (per-event line
closing / opening costs, in \$), `LineCommitmentLP` switches from
the single-`u_l` form to the Knueven–Ostrowski–Watson 2020 /
Morales-España et al. 2013 three-binary decomposition.  A startup
indicator $v_{l,t} \in [0,1]$ and a shutdown indicator
$w_{l,t} \in [0,1]$ are added (continuous but implied-binary at the optimum)
joined by the logic transition

$$
u_{l,t} - u_{l,t-1} - v_{l,t} + w_{l,t} = 0
\qquad (t > 0),
$$

with the first-block row carrying the pre-stage `initial_status`
on the right-hand side:

$$
u_{l,0} - v_{l,0} + w_{l,0} = u_l^{\text{init}}.
$$

The exclusion row $v_{l,t} + w_{l,t} \le 1$ enforces "at most one
event per block".  The objective gains
`startup_cost`$\sum_t v_{l,t}$ and `shutdown_cost`$\sum_t w_{l,t}$
(face-value, NOT scaled by block duration — events are one-time, not
per-hour).  Declaring only $u_{l,t}$ as integer is correct: C1 + C3
+ nonnegative event costs force $v, w$ to the integer up/down
transition of an integer $u$ at every optimal vertex, cutting
branching variables by ≈⅔ relative to a 3-integer formulation
[[Knueven2020]](https://doi.org/10.1287/ijoc.2019.0944),
[[Morales-Espana2013]](https://doi.org/10.1109/TPWRS.2013.2251373).

The v0 `initial_status`-as-first-block-pin semantics is suppressed
when u/v/w is active; pinning $u_{l,0}$ would over-constrain the LP
(force the breaker open at $t = 0$ even when serving demand requires
it closed).

**Min up / min down time (v1.2).**  When `LineCommitment.min_up_time`
[hours] is set together with u/v/w, an anti-flicker family of rows
is emitted (mirroring `CommitmentLP` C6):

```math
\sum_{q=t}^{t + \mathrm{UT}_t - 1} u_{l,q}
\;\geq\; \mathrm{UT}_t \cdot v_{l,t},
```

where $\mathrm{UT}\_t$ is the smallest block-count whose cumulative
duration covers `min_up_time` hours starting at block $t$.  When
$v\_{l,t} = 1$ (line closes at $t$) the right-hand side forces every
$u\_{l,q}$ in the window to 1.  Rows are skipped at the end of the
stage where $\mathrm{UT}\_t \le 1$ (trivially satisfied).  The
symmetric `min_down_time` row family uses the dual form

```math
\sum_{q=t}^{t + \mathrm{DT}_t - 1} u_{l,q}
\;+\; \mathrm{DT}_t \cdot w_{l,t}
\;\leq\; \mathrm{span}_t,
```

with $\mathrm{span}_t = \min(\mathrm{DT}_t, N - t)$.

**Max starts / min starts (v1.2).**  Two-sided rolling-window cap on
the closing-event count (mirrors `CommitmentLP` C9):

```math
\mathrm{min\_starts} \;\leq\;
\sum_{t \in W} v_{l,t}
\;\leq\; \mathrm{max\_starts}
\qquad \forall \, W,
```

where $W$ is a window defined by `starts_scope`:
`"hour"` ⇒ 1 row per block, `"day"` ⇒ 24-hour cumulative-duration
window, `"week"` ⇒ 168-hour window, `"horizon"` (default) ⇒ one row
per stage, or an explicit integer hour count.  Aliases `"month"` and
`"year"` collapse to `"horizon"` since a typical GTOpt stage is
shorter than a calendar month.  Both bounds share the same window
LHS; either side is omitted when its bound is unset.  Mirrors
PLEXOS's `Max Starts {Hour|Day|Week|...}` properties on the
`Generator` class.

**Cyclic line commitment (`LineCommitment.cycle = "stage"`).**  The
stage is a typical period repeated $`n_t = D_t / H_t`$ times (1 without
`period_hours`).  The first-block transition wraps to the last block,

```math
u_{l,0} - u_{l,N-1} - v_{l,0} + w_{l,0} = 0,
```

with no `initial_status` pin or right-hand side; the min up / down
windows and the start-up tier walk are taken modulo the $N$ blocks on
the real steps $`\Delta_b = d_b\,\kappa_t`$ (at most one full period);
start-up, shut-down and tier costs are multiplied by $n_t$ (one cycle's
transitions happen $n_t$ times).  The default `"none"` keeps the
chronological rows above on every stage.

#### Candidate-Line KVL (new corridors)

A **candidate line** has no installed capacity and an expansion column
$C_{l,t}$ = `capainst` (`capacity` unset or 0 plus `expcap` /
`expmod`), i.e. a new corridor of a transmission expansion plan.  Its
capacity rows keep $|f_{l,s,t,b}| \le C_{l,t}$, but by default its KVL
row is the plain equality

```math
-\theta_a + \theta_b + x_\tau \, f_{l,s,t,b} = -\varphi_l ,
```

which still holds when the line is **unbuilt**
($`C_{l,t} = 0 \Rightarrow f = 0`$) and then pins $\theta_b - \theta_a = -\varphi_l$: the unbuilt
corridor acts as a zero-impedance angle tie between its end buses and
changes the dispatch of the existing grid (and, through it, which
corridors look worth building).  In `cycle_basis` the same tie appears
as a cycle row through the candidate with $f = 0$.  A candidate in
parallel with an existing circuit therefore blocks that circuit's flow
as well (both share the same end angles).  This plain equality is the
default (`candidate_line_kvl_disjunctive = false`); `validate_planning`
warns when Kirchhoff is on and the system has such candidate lines,
unless you set the option explicitly.

`model_options.candidate_line_kvl_disjunctive = true` writes instead
the disjunctive form of Binato, Pereira and Granville
[[Binato2001]](https://doi.org/10.1109/59.918292)

```math
\bigl| -\theta_a + \theta_b + x_\tau \, f_{l,s,t,b} + \varphi_l \bigr|
\;\le\; M_l \,\bigl(1 - u_{l,t}\bigr),
```

two rows named `theta` (≤ half) and `theta_minus` (≥ half), with the
build indicator

```math
u_{l,t} =
\begin{cases}
C_{l,t} / \overline{C}_{l,t} & \text{LP (continuous modules)}\\[2pt]
y_{l,t} \in \{0,1\},\; C_{l,t} \le \overline{C}_{l,t}\, y_{l,t}
  & \text{integer modules, or \texttt{binary}}
\end{cases}
```

($\overline{C}$ = upper bound of `capainst`; the binary $y$ is the
column / row `kvlbuild`).  With integer modules one built module closes
the circuit — $C/\overline{C}$ would leave a line built to one of two
modules half-open — and $y = 1$ with $C = 0$ is never better than
$y = 0$.  Built, both rows collapse to the KVL equality; unbuilt, the
end angles are free.

**Big-M.**  Under `kvl_big_m_mode = shortest_path` (default) $M_l$
[rad] is the length of the shortest path between the line's end buses
over **existing** lines (not candidates, not `LineCommitment` lines, in
service in every block of the stage, finite flow bound) plus the line's
own $|\varphi_l|$, capped by the bus-angle range; `per_cycle` and
`global_theta` use the angle range alone.  `Line.kvl_big_m` caps it in
every mode

```math
M_l = \min\Bigl(\min_{P:\,a \to b} \sum_{e \in P}
  \bigl(x_{\tau,e}\,\overline{F}_e + |\varphi_e|\bigr) + |\varphi_l|,\;
  \max\bigl(\overline\theta_b - \underline\theta_a,\;
            \overline\theta_a - \underline\theta_b\bigr) + |\varphi_l|\Bigr),
```

$`\overline{F}_e`$ the larger flow-column bound of $e$ (both directions,
capped by `capainst`'s bound on expandable lines).  Along any existing
path $`|\theta_a - \theta_b| \le \sum_e (x_{\tau,e}|f_e| + |\varphi_e|)`$,
so the bound never cuts off a feasible operating point
[[Binato2001]](https://doi.org/10.1109/59.918292); the second term is
the bus-angle column range.  No existing path (a new bus reached only by
candidates): the angle range alone.

**Cycle-basis form.**  Candidate edges enter the spanning tree last
(union-find, existing lines first), so a candidate whose ends are joined
by existing lines is a co-tree edge and lies in exactly one fundamental
cycle — its own.  That cycle row becomes

```math
\Bigl|\sum_{e \in C} o_{e,C}\,
  \bigl(\chi_e f_e + \varphi_e\bigr)\Bigr|
\;\le\; \sum_{l \in C \cap \mathcal{K}} M^{C}_l \,(1 - u_l) ,
\qquad M^{C}_l = \min\bigl(M_{C,l},\; M_l\bigr),
```

($\mathcal{K}$ the candidates, $M_{C,l}$ the OTS cycle bound above; rows
`kirchhoff_cycle` / `kirchhoff_kvl_minus`), the same feasible set as the
`node_angle` form.  A candidate that is a tree edge (its ends joined only
through candidates) would lie in several cycles, and relaxing them while
it is unbuilt would also drop a loop closed only by built candidates
across that cut.  Before the build gtopt checks this from the input
topology (firm existing lines: always active, no `in_service`, no
`LineCommitment`, installed capacity > 0) and switches the whole case to
`node_angle` with a warning naming the lines; a residual case found at
LP assembly is an error, never a silent relaxation.

**LP relaxation.**  With continuous modules (or a relaxed MIP) the
slack is $M_l (1 - C/\overline{C})$: a fractional build relaxes the
voltage law in proportion to the unbuilt fraction, the usual weak
relaxation of big-M TEP models.  The LP optimum is therefore a lower
bound of the integer plan (and $\le$ the plain-equality LP).  Tight
per-line $M_l$ (the path bound, or a user `kvl_big_m`) strengthens it.
`model_options.candidate_line_kvl_indicator` picks $u$ for continuous
modules: `fraction` (default, the relaxation above, a pure LP — gtopt
warns once per case naming the continuous candidates that lie in a loop)
or `binary`, which uses the binary $y$ and $`C \le \overline{C}\,y`$ of
the integer case, so the law is exact as soon as anything is built (the
problem becomes a MIP).

**$`\overline{C}`$ of a line with `capacity` unset.**  A line marked for
expansion with `capacity` unset has no fixed capacity: $`C_{l,t}`$ is only
what it builds, $`\overline{C}_{l,t} = `$ `expcap`·`expmod` (or `capmax`).
When that is not finite (an "unlimited" sentinel $`\ge 10^{20}`$) the
indicator $`u = C/\overline{C}`$ needs a finite $`\overline{C}`$:
`model_options.expansion_capacity_bound_mode` sets
$`\overline{C}_{l} = 3\,\mathrm{SIL}(kV_l)`$ (`by_voltage`, the
short-line St. Clair loadability; $`kV_l`$ = `Line.voltage`, else the
lower bus kV) or `default_expansion_capacity_bound` (5000 MW; `fixed`,
or no kV known), and adds $`C_{l,t} \le \overline{C}_l`$.  The same
$`\overline{C}_l`$ is the flow range $`F`$ of the line-loss model of such a
line (segment widths $`F/K`$, tangent points, secant chords), which is
otherwise undefined.  `off` keeps the plain equality.
See [input data](../input-data.md#unset-capacity-on-an-expansion-line).

Default (`false`): every LP is byte-identical to the plain form.
<!-- source: source/kirchhoff_candidate.cpp, source/kirchhoff_cycle_basis.cpp, source/line_lp.cpp (bound_unset_expansion), include/gtopt/expansion_capacity_bound.hpp -->

### 5.6 bis LinDistFlow Distribution Network

`model_options.network_model = "lindistflow"` replaces the DC angle rows
of §5.6 by the linearised DistFlow model of radial distribution
feeders (Baran & Wu, *IEEE Trans. Power Delivery* 4(2), 1989,
[doi:10.1109/61.25627](https://doi.org/10.1109/61.25627)).  The default
`"dc"` builds the LP of §5.6 unchanged.  The name states the physics,
not the solver form: `"dc"` covers both transport and the DC power
flow (`use_kirchhoff`, both `kirchhoff_mode`s), and later models can
take sibling names (`"distflow_socp"`, `"ac_slp"`).

**Variables** (per scenario $s$, stage $t$, block $b$):

| Symbol | Column | Bounds |
|--------|--------|--------|
| $`w_{n}`$ | `Bus.vsq` — squared voltage $`\lvert V_n\rvert^2`$ [p.u.²] | $`[\underline{v}_n^2, \overline{v}_n^2]`$ (`vmin_pu`, `vmax_pu`); slack: $`w = v_{\text{ref}}^2`$ |
| $`Q_{\ell}`$ | `Line.qflow` — reactive flow A→B [MVAr] | free |
| $`q_{g}`$ | `Generator.qgen` [MVAr] | $`[\underline{q}_g, \overline{q}_g]`$ |
| $`y_{\ell}`$ | `Line.vsqtap` — $`w_{a}/t_\ell^2`$ (optimised taps) | $\ge 0$ |

$`P_\ell`$ is the line's signed active flow (the flow columns of §5.5).
In every row below $`V_\ell^2`$ is the impedance base of the line:
kV² of its `voltage` ($r$, $x$ in Ω), $`S_\text{base}`$ of a line without
voltage under `line_impedance_units = "pu"` ($r$, $x$ in p.u., as in
§5.6), else kV² of the receiving bus.

**Reactive balance** (`Bus.qbalance`, one row per bus and block):

```math
\sum_{g \in G_n} Q_g \;-\; \sum_{d \in D_n} \rho_d\, \ell_d
\;+\; B_n\, w_n \;+\; \sum_{\ell:\, b(\ell)=n} Q_\ell
\;-\; \sum_{\ell:\, a(\ell)=n} Q_\ell \;=\; 0
```

with $`Q_g = q_g`$ when the generator has `qmin`/`qmax`, else
$`Q_g = \rho_g p_g`$;
$\rho = \operatorname{sign}(\text{pf}) \tan(\arccos\lvert\text{pf}\rvert)$
from the signed `power_factor`
(unity when unset), $`\ell_d`$ the served load and $`B_n`$ the bus
`shunt_q` (MVAr at 1 p.u.: line charging and capacitor banks).
A demand with `qload` $`\hat{Q}_{d,b}`$ [MVAr at full `lmax`] uses
$`\rho_{d,b} = \hat{Q}_{d,b} / \overline{\ell}_{d,b}`$ per block, so its
reactive load scales with the served share (it overrides
`power_factor`).

**Line charging** (`Line.shunt_q` $`= b_\ell`$, MVAr at nominal voltage,
existing non-switchable lines).  The π model puts half at each end:
$`+\tfrac{1}{2} b_\ell\, w_b`$ in the reactive balance of $b(\ell)$ and
$`+\tfrac{1}{2} b_\ell\, w_a / t_\ell^2`$ (or $`+\tfrac{1}{2} b_\ell\, y_\ell`$
with an optimised tap) at $a(\ell)$: the charging sits on the series
side of the tap.  Candidate and switchable lines get none (their
status would multiply $w$).

**Voltage set-points** (`ldf_use_vset`).  A generator with `vset`
$`\hat{v}_g`$ fixes $`w_{n(g)} = \hat{v}_g^2`$ (the bus bounds).

**Generator capability** (`ldf_use_smax`, `Generator.smax` $`S_g`$).
$`\cos\theta_k\, p_g + \sin\theta_k\, Q_g \le S_g`$ on the
$`\max(K, 4)`$ polygon directions; with a fixed power factor the row is
$`p_g (\cos\theta_k + \rho_g \sin\theta_k) \le S_g`$.

**Voltage drop** (`Line.vdrop`, per line and block), with $`r_\ell`$,
$`x_\ell`$ in Ω and $`V_\ell`$ the line `voltage` [kV] (kV² = Ω·MW):

```math
\frac{w_{a}}{t_\ell^2} \;-\; w_{b} \;-\; \frac{2\,(r_\ell P_\ell + x_\ell Q_\ell)}{V_\ell^2} \;=\; 0
```

$`t_\ell`$ is the fixed `tap_ratio` (default 1).  A line with
`tap_ratio_min`/`tap_ratio_max` replaces $`w_a/t_\ell^2`$ by $`y_\ell`$ and
adds the `Line.tap` rows

```math
\frac{w_a}{\overline{t}_\ell^{\,2}} \;\le\; y_\ell \;\le\; \frac{w_a}{\underline{t}_\ell^{\,2}},
```

an exact linear change of variable for a continuous tap: every
feasible $`(w_a, y_\ell)`$ gives
$`t_\ell = \sqrt{w_a/y_\ell} \in [\underline{t}_\ell, \overline{t}_\ell]`$.  The optimal tap is reported
through `Line.vsqtap` and `Bus.vsq`.

**Three-phase coupling** (`model_options.ldf_phase_model = "coupled"`,
default `"balanced"`; internal #1158).  On a per-phase network (one bus
per phase, one line per phase conductor, e.g. `opendss2gtopt
--phase-model coupled`) the line $`\ell`$ of phase $`\varphi`$ lists the
other phase lines $`\psi`$ of its section with the mutual impedance
$`z_{\varphi\psi} = r_{\varphi\psi} + j x_{\varphi\psi}`$
(`Line.ldf_phase`, `ldf_mutual_lines`, `ldf_mutual_resistance`,
`ldf_mutual_reactance`; Ω at $`V_\ell`$).  The drop row becomes the
three-phase LinDistFlow of Gan & Low (PSCC 2014) and Arnold et al.
(IEEE PES GM 2016), with the phase voltages taken balanced,
$`V_\psi/V_\varphi \approx e^{j\delta}`$,
$`\delta = \theta_\psi - \theta_\varphi`$,
$`\theta_{a,b,c} = 0, -120^\circ, +120^\circ`$:

```math
\frac{w_{a}}{t_\ell^2} - w_{b}
- \frac{2\,(r_\ell P_\ell + x_\ell Q_\ell)}{V_\ell^2}
- \sum_{\psi} \frac{2\,\big[(r_{\varphi\psi}\cos\delta - x_{\varphi\psi}\sin\delta)\,P_\psi
  + (x_{\varphi\psi}\cos\delta + r_{\varphi\psi}\sin\delta)\,Q_\psi\big]}{V_\ell^2} = 0,
```

i.e. $`2\,\mathrm{Re}[z_{\varphi\psi}\,\overline{S_\psi}\,e^{j\delta}]/V_\ell^2`$
per partner ($`-r \mp \sqrt{3}x`$ and $`-x \pm \sqrt{3}r`$ for
$`\delta = \pm 120^\circ`$).  Balanced flows on a section with equal
self and mutual terms give the positive-sequence drop
$`2((r_s - r_m)P + (x_s - x_m)Q)/V^2`$.  The loop rows take the
imaginary part, $`P_\psi`$ coefficient $`x\cos\delta + r\sin\delta`$ and
$`Q_\psi`$ coefficient $`x\sin\delta - r\cos\delta`$ over
$`V_\ell^2 v_0^2`$.  The phase lines of a section share their
orientation; a coupled line must be an existing line (not a candidate,
an alternative, replaced or switchable).  Rows and columns are those of
the per-phase model; each three-phase drop row gains the partners' flow
columns.  See an internal design note.

**Zero-impedance ties** (`model_options.tiny_reactance_mode = "tie"`,
default).  As in the DC model (§5.6, "DC Links and Zero-Impedance
Ties"), a LinDistFlow line whose drop coefficients are numerically
negligible collapses to a tie: when both

```math
\frac{\lvert r_\ell \rvert}{V_\ell^2} < \epsilon_X^{\text{abs}}
\quad\text{and}\quad
\frac{\lvert x_\ell \rvert}{V_\ell^2} < \epsilon_X^{\text{abs}}
```

(or $`r_\ell = x_\ell = 0`$), with $`\epsilon_X^{\text{abs}}`$ =
`model_options.dc_line_reactance_threshold` (default $10^{-6}$ p.u.) and
$`V_\ell`$ the line `voltage`, else the receiving bus voltage (the $V$
the drop row uses; $`\lvert Z/V^2\rvert`$ in p.u. on a 1 MVA base, the
Kirchhoff $`x_\tau`$ measure), or 1 on a line without voltage under
`line_impedance_units = "pu"` (R, X already in p.u.), the drop row
becomes

```math
\frac{w_{a}}{t_\ell^2} \;-\; w_{b} \;=\; -\delta_\ell
```

($`t_\ell`$ and the SLP offset $`\delta_\ell`$ kept; with optimised taps
$`y_\ell - w_b = -\delta_\ell`$).  $`P_\ell`$ and $`Q_\ell`$ stay free
within the rating and in both balances, and the line still joins its
buses for radiality, loops and islands (a loop row sees a zero angle
drop).  The tie is lossless: no active-loss model and no reactive-loss
secants, unless `model_options.tie_line_losses = true`.  A candidate tie
keeps its big-M drop pair; its hull rows have no drop terms and are not
emitted.  The relative per-level floors of the DC model (medians of the
θ lines) do not apply, and the resistance is held to the same floor
(`dc_line_resistance_threshold` only drops a line's loss model).  With
`model_options.ldf_tie_floor = "level"` (default `"absolute"`) the
floor is per voltage level, as in the DC model but over the LinDistFlow
lines themselves:

```math
\epsilon_X(V) \;=\; \max\Bigl(\epsilon_X^{\text{abs}},\;
  \rho \cdot \operatorname{median}_{\ell \in \mathcal{L}^{\mathrm{LDF}}_V}
  \frac{\lvert z_\ell \rvert}{V^2}\Bigr)
```

($\rho$ = `tiny_reactance_rel_threshold`, default 0.01;
$`\lvert z_\ell \rvert = \sqrt{r_\ell^2 + x_\ell^2}`$), and both
$`\lvert r_\ell \rvert / V^2`$ and $`\lvert x_\ell \rvert / V^2`$ must be
below it.  The AC
check merges such a line like a DC tie (`ac_check_tie_mode = merge`);
`ldf_ac_check` keeps its physical $r_\ell, x_\ell$.  On the Santiago MV
case the 12.5 kV segments ($`0.000171 + j0.0003`$ Ω:
$`1.1 \cdot 10^{-6}`$ and $`1.9 \cdot 10^{-6}`$ p.u.) sit just above
the absolute floor; the per-level floor ($`\approx 2.7 \cdot 10^{-6}`$
from a median $`\lvert Z \rvert/V^2 \approx 2.7 \cdot 10^{-4}`$) ties
them.  `tiny_reactance_mode = "dc"` (legacy) keeps the full drop row on
every line.

**MVA polygon** (`Line.mva`, $k = 0,\dots,K-1$,
$`\theta_k = 2\pi k / K`$, $K$ = `mva_polygon_sides`, default 8):

```math
\cos\theta_k\, P_\ell + \sin\theta_k\, Q_\ell \;\le\; f_{\ell b}\, S_\ell
```

$`S_\ell`$ is the expansion capacity column $`\bar{C}_\ell`$ (§5.11) when
the line expands — reconductoring and transformer upgrades size the
MVA rating — and otherwise the larger directional thermal limit of the
flow columns (or `Line.smax` with `ldf_use_smax`), tightened to the
block's dynamic rating $`R^{\mathrm{DLR}}_{\ell b}`$ when `Line.dlr` is set.
$`f_{\ell b}`$ = `Line.ldf_rating_factor` (default 1) is a per-block
thermal derate (ambient temperature) that follows the installed
capacity.  The polygon circumscribes the circle, so a flow at a vertex
reaches $`S_\ell/\cos(\pi/n)`$ (+8.2 % at $`n = 8`$); with
`model_options.mva_polygon_inscribed` every radius is scaled by
$`\cos(\pi/n)`$ and $`\sqrt{P_\ell^2+Q_\ell^2} \le S_\ell`$ holds exactly.  An expandable line under DLR adds a second polygon with
right-hand side $`R^{\mathrm{DLR}}_{\ell b}`$ (rows $`K, \dots, 2K-1`$)
when that rating is below $`\overline{C}_\ell`$.  The polygon circumscribes the circle
$P^2 + Q^2 \le S^2$: it over-estimates the rating by at most
$1/\cos(\pi/K) - 1$ (8.2 % for $K = 8$, 2.0 % for $K = 16$).

*Reactive box* (`model_options.ldf_qflow_bound = "rating"`; default
`"free"`).  The polygon's vertices sit at angles
$`2\pi(k+\tfrac12)/K`$ at distance $`R/\cos(\pi/K)`$, so every feasible
point has

```math
\lvert Q_\ell \rvert \;\le\; R \cdot f(K), \qquad
f(K) = \frac{\max_k \sin\bigl(2\pi(k+\tfrac12)/K\bigr)}{\cos(\pi/K)}
```

($`R`$ the polygon radius of the block, rating factor and inscribed factor
included; $`\overline{C}_\ell`$ for an expandable or candidate line),
attained at a vertex: the box is exact ($`f = 1`$ when 4 divides $`K`$,
$`1/\cos(\pi/K)`$ when $`K \equiv 2 \pmod 4`$, in between for odd
$`K`$, e.g. $`f(3) = \sqrt3`$).  With `"rating"` it becomes the bound of
the `Line.qflow` column, so the free columns turn boxed without cutting
anything.  Lines without a finite rating or polygon stay free.

**Candidate lines** (a line with no installed capacity and an
expansion column $`C_\ell \in [0, \overline{C}_\ell]`$,
$`\alpha_\ell = C_\ell/\overline{C}_\ell`$): the voltage law holds only
when the circuit is built, so the drop row becomes two disjunctive rows
(`Line.vdrop`) and two hull rows (`Line.vdropcap`), with
$`z_\ell = 2(r_\ell P_\ell + x_\ell Q_\ell)/V_\ell^2`$:

```math
\Bigl\lvert \frac{w_a}{t_\ell^2} - w_b - z_\ell \Bigr\rvert \le M_\ell\,(1 - \alpha_\ell),
\qquad
\lvert z_\ell \rvert \le M_\ell\, \alpha_\ell
```

$`M_\ell`$ is the largest $`\lvert w_a/t^2 - w_b\rvert`$ the bus bounds and
the tap range allow (bounds above 1.5 p.u. are capped there), so it
comes from data, not from a tuning constant.  The pair is the McCormick
hull of the bilinear "drop of a fraction $\alpha$ of the circuit",
$`z = \alpha (w_a/t^2 - w_b)`$: exact for $\alpha \in \lbrace 0, 1\rbrace$
(`integer_expmod`, MIP), and in the LP relaxation a fractional build
carries only the flow its fraction of the voltage band allows.  The
MVA polygon on $`C_\ell`$ forces $P = Q = 0$ when $`C_\ell = 0`$.

**Replacement alternatives** (`Line.replaces`, reconductoring or a
regulator in place of a section).  The alternatives $k$ of an existing
line $e$ are candidates as above, with
$`\alpha_k = C_k/\overline{C}_k`$; the existing line keeps its law only
while none is built:

```math
\sum_k \alpha_k \le 1,
\qquad
\Bigl\lvert \frac{w_a}{t_e^2} - w_b - z_e \Bigr\rvert \le M_e \sum_k \alpha_k,
\qquad
\cos\theta_j P_e + \sin\theta_j Q_e \le S_e \Bigl(1 - \sum_k \alpha_k\Bigr)
```

(`Line.replace`, the relaxed `Line.vdrop` pair, the shrunk polygon).  A
built alternative swaps the impedance, rating and taps of the section
instead of adding a parallel circuit.

*Hull form* (`model_options.ldf_disjunction = "hull"`).  With
$`y_0 = 1 - \sum_k \alpha_k`$ for the existing section and
$`y_k = \alpha_k`$ for the alternatives ($`\sum_{k \ge 0} y_k = 1`$),
each alternative keeps its own flows $`P_k, Q_k`$ (they sum to the
section flow in the bus balances) and its polygon scaled by $`y_k`$,
and one exact drop row replaces the big-M pairs:

```math
\frac{w_a}{t^2} - w_b = \sum_{k \ge 0} \frac{2\,(r_k P_k + x_k Q_k)}{V^2}
```

At binary $`y`$ only the active alternative carries flow, so the row is
its drop; at fractional $`y`$ it is the convex hull of the disjunction,
while the big-M form lets $`\alpha \in (0,1)`$ relax both the old and the
new drop row and hold the voltage band with no physical network behind
it (an LP lower bound that is too weak, and LP fractions that mislead a
candidate shortlist).  The hull needs the same fixed tap $`t`$ on the
section and the alternative (an alternative with a tap variable or a
different tap keeps big-M, with a log line).  It covers mutually
exclusive alternatives only: a parallel candidate (an independent
circuit, whose "not built" disjunct leaves $`w`$ free) and a switchable
line keep their big-M rows, and so do the loop (angle) rows.

*Per-circuit big-M* (`model_options.ldf_big_m = "circuit"`).  The
default M is the range of $`w_a/t^2 - w_b`$ allowed by the voltage
bounds.  At a binary point exactly one circuit of a replaced section is
in service (the old line or one alternative), and its drop row holds, so
$`\lvert w_a/t^2 - w_b\rvert \le D_k`$ with
$`D_k = S_k \sqrt{k_{r,k}^2 + k_{x,k}^2} / \cos(\pi/n)`$ for the circuit $k$ in service ($`S_k`$ its rating,
$`k_r = 2r/V^2`$, $`k_x = 2x/V^2`$; the polygon circumscribes the
circle).  The replaced line's relaxed row takes $`\min(M, D_k)`$ as the
coefficient of each $`\alpha_k`$, and an alternative's own relaxed row
takes $`\min(M, \max_{j \ne k} D_j)`$ over the old line and the other
alternatives.  The bound assumes whole builds (binary $`\alpha`$) and
equal fixed taps; elsewhere the voltage-bound M stays.

*Reactive series losses* (`model_options.ldf_q_loss_segments = n`).
The loss $`r(P^2 + Q^2)/V^2`$ is separable: its P part is the loss mode
of §5.5, and the Q part is
$`\ell^Q = \sum_{s=1}^{n} \tfrac{r}{V^2} h (2s-1)\, \delta_s`$ with
$`h = S/n`$, $`0 \le \delta_s \le h`$,
$`\sum_s \delta_s = q^+ + q^-`$, $`q^+ - q^- = Q`$ (secants of $`Q^2`$
with increasing slopes, so the segments fill in order while the loss is
priced), half of $`\ell^Q`$ drawn at each end's active balance.  The
secants over-estimate $`rQ^2/V^2`$ by at most $`r h^2/(4V^2)`$.  At a
negative price at either end the LP gains by inflating the loss through
$`q^+ q^- > 0`$ (a fictitious two-way Q); `ldf_q_loss_guard = true`
adds a binary $z$ with $`q^+ \le S z`$, $`q^- \le S(1-z)`$, so
$`q^+ + q^- = \lvert Q\rvert`$ exactly (the split of the flow into
$`q^\pm`$ and the secant segments follow Franco et al. [[48]](#ref48),
whose loss-minimising objective keeps them tight; the binary is
gtopt's guard for priced losses); the residual freedom, filling a
later segment first, is bounded by the secant through the origin.  The loss
stays out of the drop row (LinDistFlow).

**Switchable lines** (`Line.switchable`).  A binary $`x_e`$ per
(scenario, stage) (`Line.switch`) gives
$`\lvert w_a/t_e^2 - w_b - z_e\rvert \le M_e(1 - x_e)`$ and the polygon
$`\cos\theta_j P_e + \sin\theta_j Q_e \le S_e x_e`$.

**Radiality** (`model_options.ldf_radiality`).  With $`y_e`$ the status
of edge $e$ (1 for a fixed line, $`x_e`$, $`\alpha_k`$, or
$`1 - \sum_k \alpha_k`$; the lines of one bus pair share a binary
$`y_e \ge s_\ell`$, $`y_e \le \sum_\ell s_\ell`$), a fictitious
single-commodity flow $`f_e`$ makes the in-service edges a spanning
forest rooted at the $`N_{\text{src}}`$ source buses:

```math
\sum_e y_e = N - N_{\text{src}},
\qquad
\sum_{e \to i} f_e - \sum_{e \leftarrow i} f_e = 1 \;\; (i \text{ not a source}),
\qquad
\lvert f_e \rvert \le N y_e
```

Generators do not make a bus a root: every non-source bus, with or
without DER, is reached from a source (no island fed by DER), the
DG-aware treatment of Lavorato et al. [[49]](#ref49) (a fictitious
demand of one at every bus).  `model_options.ldf_radiality_form`
selects the rows:

- `"scf"` (default): the rows above.
- `"st_scf"`: spanning-tree parent rows
  $`\beta_{ab} + \beta_{ba} = y_e`$, $`\sum_{a} \beta_{ai} = 1`$ for each
  non-root bus $i$, $`\beta_{ai} = 0`$ into a root, with the directed
  flow caps $`f_e \le U_e \beta_{ab}`$, $`-f_e \le L_e \beta_{ba}`$
  (continuous $`\beta`$: valid inequalities that tighten the relaxation).
- `"mcf_st"`: the spanning-tree rows plus one commodity per non-root bus
  $k$, $`0 \le g^k_{ab} \le \beta_{ab}`$, net inflow 1 at $k$ and 0 at
  the other non-root buses (no SCF); $`2\lvert E\rvert(N - N_{\text{src}})`$
  columns.

Cortés et al. [[50]](#ref50) (an arXiv preprint) compare these groups
on the 33-, 136- and 417-bus systems: the ST-based groups are the
fastest on the small and medium systems, MCF+ST on the 417-bus one.

With `ldf_big_m = "circuit"` the SCF bounds are per edge: on a bridge
whose sides C and O hold $`n_C`$ and $`n_O`$ non-root buses the flow
into C is $`n_C`$ when C has no root, $`-n_O`$ when O has none, and in
$`[-n_O, n_C]`$ otherwise; an edge on a cycle keeps
$`\pm(N - N_{\text{src}})`$.

**Radiality per zone** (`Bus.ldf_radial = false`).  The buses of a
meshed sector join the roots: an edge between two meshed buses carries
no radiality rows, and $`N_{\text{src}}`$ counts the sources plus the
meshed buses, so the radial feeders hanging from a meshed sector stay
radial while the sector keeps its loops.

**Reliability indices** (`model_options.reliability_mode = "radial_flow"`,
Jooshaki et al. [[60]](#ref60)).  On the parent binaries $`\beta`$ of the
spanning-tree forms (`ldf_radiality_form` defaults to `"st_scf"` under
this mode; `"scf"` is rejected), with $`\bar P_i`$ the stage-average
load and $`N_i`$ the customers (`Demand.customers`) of a non-root bus
$i$, $`P = \sum_i \bar P_i`$, $`N`$ all customers, two fictitious
directed flows give the load and the customers below every arc:

```math
0 \le d_{ab} \le P\,\beta_{ab}, \quad
\sum_{a} d_{ai} - \sum_{b} d_{ib} = \bar P_i, \qquad
0 \le h_{ab} \le N\,\beta_{ab}, \quad
\sum_{a} h_{ai} - \sum_{b} h_{ib} = N_i
```

(`Line.relload`, `Line.relcust`, `Bus.relload`, `Bus.relcust`).  The
load of the feeder of bus $i$, $`F_i`$ (`Bus.relfeedload`; $`G_i`$ for
customers), is propagated down the tree,
$`\lvert F_b - d_{ab}\rvert \le P(1 - \beta_{ab})`$ on a head arc
($a$ a root) and $`\lvert F_b - F_a\rvert \le P(1 - \beta_{ab})`$
otherwise, and the load upstream of a non-head arc is
$`u_{ab} \ge F_b - d_{ab} - P(1 - \beta_{ab})`$, $`u_{ab} \ge 0`$
(`Line.relupload`; `reliability_upstream_form = "feeder_label"`, the
default).  `"first_branch"` uses the path form of [[60]](#ref60),
eqs. (17)–(21): $`z_{\ell,h} \ge 1 + \sum_{\ell' \in m}(y_{\ell'} - 1)`$
over every path $m$ from section $\ell$ to head section $h$,
$`\sum_h z_{\ell,h} = y_\ell`$,
$`u_\ell \ge \lvert d_h\rvert - \lvert d_\ell\rvert - P(1 - z_{\ell,h})`$
(at most 10 000 paths).  A failure of section $\ell$ (rate
$`\lambda_\ell`$ = `failure_rate` × `length` [1/yr], repair time
$`t^r_\ell`$, switching time $`t^{sw}_\ell`$, status $`s_\ell`$)
interrupts the customers below it for $`t^r`$ and the rest of its
feeder for $`t^{sw}`$ (no back-feeding through tie lines):

```math
\begin{aligned}
ENS_\ell &\ge \lambda_\ell\,(t^r_\ell \lvert d_e\rvert + t^{sw}_\ell u_e)
  - \lambda_\ell (t^r_\ell + t^{sw}_\ell) P (1 - s_\ell) \\
CID_\ell &\ge \lambda_\ell\,(t^r_\ell \lvert h_e\rvert + t^{sw}_\ell \eta_e)
  - \lambda_\ell (t^r_\ell + t^{sw}_\ell) N (1 - s_\ell) \\
CI_\ell &\ge \lambda_\ell\,(\lvert h_e\rvert + \eta_e) - \lambda_\ell N (1 - s_\ell)
\end{aligned}
```

with $`\lvert d_e\rvert = d_{ab} + d_{ba}`$, and
$`EENS = \sum_\ell ENS_\ell`$ [MWh/yr],
$`SAIDI = \sum_\ell CID_\ell / N`$ [h/(cust·yr)],
$`SAIFI = \sum_\ell CI_\ell / N`$ [int./(cust·yr)] (the
`ReliabilityZone` columns `eens`, `saidi`, `saifi`).  The lower bounds
are exact at the optimum where the objective is strictly increasing in
the index; in a flat zone of a five-zone scheme the reported index may
sit anywhere in the zone (the objective is exact).  The yearly costs
enter as $`\text{cost} \cdot \Delta_t / 8760`$: `eens_cost` · EENS; the
linear scheme $`I (x - B)`$ (`<index>_incentive_rate`,
`<index>_benchmark`); the five-zone scheme of [[61]](#ref61),
eqs. (30)–(41): $`x = \sum_{k=1}^5 \sigma_k`$ with
$`\sigma_1 \le RCP`$, $`\sigma_2 \le RP - RCP`$,
$`\sigma_3 \le (PP - RP)\,\omega_{DZ}`$, $`\sigma_4 \le PCP - PP`$,
$`\sigma_5 \le M \omega_{PC}`$,
$`\omega_{DZ} \le \sigma_2/(RP - RCP)`$,
$`\omega_{PC} \le \sigma_4/(PCP - PP)`$, $`\omega_{PC} \le \omega_{DZ}`$
(binaries; relaxed under `continuous_phases`), and the incentive
$`Inc \ge -IRR(RP - RCP) + IRR\,\sigma_2 + IPR\,\sigma_4`$,
$`Inc \ge -IRR(RP - RCP)`$.  Two lines of one bus pair that can be in
service together (other than a line and its `replaces` alternatives)
are rejected.

**Loop rows** (`model_options.ldf_loop_rows = "auto"`).  On a radial
network the balances fix every flow; around a loop the split between
the paths is free in the rows above.  The phase-angle condition of the
branch flow model (Farivar & Low, *IEEE Trans. Power Syst.* 28(3),
2013, [doi:10.1109/TPWRS.2013.2255317](https://doi.org/10.1109/TPWRS.2013.2255317)),
linearised as in Bolognani & Zampieri (*IEEE Trans. Power Syst.*
31(1), 2016, [doi:10.1109/TPWRS.2015.2395452](https://doi.org/10.1109/TPWRS.2015.2395452)),
gives the angle drop of line $e$

```math
\theta_a - \theta_b = \frac{x_e P_e - r_e Q_e}{V_e^2\, v_{0,e}^2} + \varphi_e
```

($`V_e`$ the line voltage, the impedance referred to that side,
$`v_{0,e}`$ = `Line.ldf_v0_pu` the linearisation point, default 1;
$`\varphi_e`$ = `phase_shift_deg`; the tap enters only the $`w`$ row).
It is imposed on the lines of the fundamental cycles of the in-service
LinDistFlow lines (§5.6 cycle basis; none on a radial network), in one
of two forms (`model_options.ldf_mesh_form`):

- `"angle"` (default): an angle column $`\theta_{n,b}`$ per meshed bus
  and block (`Bus.ldftheta`, $`\lvert\theta\rvert \le \pi`$, one bus per
  meshed component pinned to its `reference_theta`, else 0) and the row
  above per meshed line (`Line.ldfangle`).  A line whose status
  $`y_e`$ is not fixed (candidate, switchable, replaced) gets the
  disjunctive pair of DC expansion planning,
  $`\lvert \theta_a - \theta_b - d_e - \varphi_e\rvert \le M_e(1 - y_e)`$,
  $`M_e = 2\pi + \beta_e + \lvert\varphi_e\rvert`$, with
  $`\beta_e = (\lvert x_e\rvert + \lvert r_e\rvert) S_e / (V_e^2 v_{0,e}^2)`$
  the bound of the drop $`d_e`$ from the MVA rating $`S_e`$ ($`\pi/2`$
  when unrated).  A candidate that opens or closes a loop touches only
  its own rows (Kocuk et al., *Oper. Res.* 64(4), 2016,
  [doi:10.1287/opre.2015.1471](https://doi.org/10.1287/opre.2015.1471)).
- `"cycle"`: no angle columns, one row per fundamental cycle $C$
  (`Line.ldfloop`),
  $`\sum_{e \in C} \epsilon_e d_e = -\sum_{e \in C} \epsilon_e \varphi_e`$,
  disjunctive with $`M_C \sum_{e \in C}(1 - y_e)`$,
  $`M_C = \sum_{e \in C} (\beta_e + \lvert\varphi_e\rvert)`$, when the
  cycle holds a non-fixed line — the smaller form for LPs without
  candidates (Hörsch et al., *Electr. Power Syst. Res.* 158, 2018,
  [doi:10.1016/j.epsr.2017.12.034](https://doi.org/10.1016/j.epsr.2017.12.034)).
  With candidate or switchable lines in a loop the cycle form is a
  relaxation, not exact: the basis is built on the graph with every
  line, so when two fundamental cycles share an open line both rows
  relax while the remaining in-service paths may still close a loop that
  then has no row.  The angle form (a row per line on fixed bus angles)
  stays exact; it is the default and the form for MIPs.

With the loop rows, two paths of impedance $`Z_A, Z_B`$ share a load
$`S`$ as the current divider $`S_A = S\,\overline{Z_B}/\overline{(Z_A + Z_B)}`$;
parallel transformers with different $`\varphi`$ or unequal taps carry
the circulating flow of the linearised model.

**Mixed per-zone model** (`model_options.ldf_voltage_max` $= V_{\max}$).
Buses above $`V_{\max}`$ (or with `Bus.network_model = "dc"`) keep the
DC model of §5.6 (angle columns, KVL rows); the others get the
LinDistFlow rows above.  A line between the zones is a boundary branch
(an AT/MT transformer): its DC-zone end has $`w = v_{\text{set}}^2`$
fixed (`reference_voltage`, else 1 p.u.) and no reactive balance, so
its $`Q_\ell`$ is the reactive supply from the transmission side; the
drop row, taps and MVA polygon are the LinDistFlow ones, with the
impedance referred to the line voltage (the MV side).  By default
(`ldf_boundary_q = "pf_band"`) the exchange stays in a power-factor band.
With $`d = \pm 1`$ the orientation of the branch into the LinDistFlow
zone, $`Q^{\text{in}}_\ell = d\,Q_\ell`$ the reactive and
$`p^+_\ell, p^-_\ell \ge 0`$ the active import / export of the zone
(#1044):

```math
-k_{\text{cap}}\,p^+_\ell - k_e\,p^-_\ell
\;\le\; Q^{\text{in}}_\ell \;\le\;
k_{\text{ind}}\,p^+_\ell + k_e\,p^-_\ell,
\qquad k = \tan(\arccos \mathrm{pf})
```

- **Import band.**  $`k_{\text{ind}}`$ / $`k_{\text{cap}}`$ from
  `ldf_boundary_pf_ind` / `ldf_boundary_pf_cap` (both default
  `ldf_boundary_pf`, 0.95, an assumption to be set from the grid code
  of the connection point).  The Chilean NTSyCS 2026 (Res. Ex. 45,
  Art. 5-18, regulated customers, control point at the MV bars of the
  primary substation) asks below 30 kV for 0.93 inductive / 0.96
  capacitive: $`Q^{\text{in}} \le 0.395\,P`$ and
  $`Q^{\text{in}} \ge -0.292\,P`$ while the zone draws power.
- **Export term** (`ldf_boundary_export_q`).  The norm is a withdrawal
  requirement with no export rule.  `"free"` (default):
  $`k_e = 100`$, a cone (pf ≥ 0.01) that only the MVA polygon binds once
  the export exceeds 1 % of the rating; it keeps the row coefficients
  within $`[k, 100]`$ instead of a big-M.  `"band"`:
  $`k_e = \tan(\arccos \mathrm{pf})`$ with `ldf_boundary_pf`, the symmetric band
  on export.
- **Columns.**  A directional flow column (loss modes with
  $`P^+, P^- \ge 0`$, lower bound ≥ 0) is $`p^+`$ or $`p^-`$ by its
  orientation.  A signed flow column (lossless, `tangent_signed_flow`)
  gets two columns `Line.bndpin` and $`p^+ - p^- = d\,P_\ell`$.  Before
  #1044 the signed column entered the band directly, so
  $`(k_{\text{ind}} + k_{\text{cap}})\,P^{\text{in}} \ge 0`$: a
  distribution head could never export (MV CMg ~0, PMGD curtailed).
- **Import / export guard** (`ldf_boundary_export_guard`, default
  `true`).  The band is not convex (two cones, one per direction): with
  $`p^+, p^-`$ free to rise together by $`\delta`$ the LP widens it by
  $`(k_{\text{ind}} + k_e)\,\delta`$, so the LP relaxation voids it.  A
  binary $`z`$ per branch and block (`Line.bnddir`, the pattern of
  `ldf_q_loss_guard`) closes it:
  $`\sum p^+ \le R^+ z`$, $`\sum p^- \le R^-(1 - z)`$, with
  $`R^\pm`$ the flow ratings of each direction (column bounds, or the
  expansion ceiling), so $`M`$ is the physical rating, not a big-M.
  A cost $`c`$ on $`p^+ + p^-`$ would not replace it: it is not a tie
  break but the price of violating the band,
  $`2c/(k_{\text{ind}} + k_e)`$ per MVAr, so a $`c\cdot\varepsilon`$
  cost leaves the band void as soon as $`Q`$ has any value (measured on
  a one-head toy with HiGHS: $`c`$ = 0, 1e-6, 1e-2 and even 10 USD/MWh
  all import 4 MVAr through a band of 1.98 MVAr; the guard sheds as it
  must).
  With the guard there is no degeneracy left to break ($`z`$ is free
  only at $`P^{\text{in}} = 0`$, where $`p^\pm = 0`$).  `false` keeps
  the LP relaxation; a `continuous_phases` phase relaxes $`z`$ too.
- **Unrated branch.**  Without finite ratings the guard cannot be
  built: the branch keeps the pre-#1044 LP (a signed column cannot
  export, a directional one has the symmetric export term) and a
  warning asks for `tmax_ab` / `tmax_ba`.

`"free"` drops the band, and `ldf_boundary_q_cost` prices
$`\lvert Q_\ell\rvert`$.  With the angle-form loop rows a loop may run
through both zones: the DC buses enter the angle rows with their DC
angle columns, and the DC lines keep their own KVL rows (both rows are
in radians on each line's own voltage base, so no base conversion
crosses the transformer).  The mixed model defaults `kirchhoff_mode` to
`node_angle` for those DC angle columns; with `cycle_basis` (or the
cycle form) only the loops inside each zone are modelled.  Radiality treats the DC ends of the boundary
branches as roots.

**Discrete taps** (`Line.tap_steps` $= m$).  Positions
$`t_k = \underline{t} + k(\overline{t} - \underline{t})/m`$, one binary
$`\delta_k`$ each (`Line.tapsel`), with
$`\sum_k \delta_k = 1`$ and
$`\lvert y - w_a/t_k^2 \rvert \le M_t (1 - \delta_k)`$,
$`M_t = \overline{w}_a (1/\underline{t}^2 - 1/\overline{t}^2)`$; the
continuous range rows stay, so the LP relaxation is the continuous tap.

**Capacitor banks** (`capacitor_array`).  Steps in service
$`n_{c,b} \ge 0`$ (integer for a switched bank) inject
$`q_c\, \underline{v}_i^2\, n_{c,b}`$ into the reactive balance of bus
$i$, with $`\lvert q_c\rvert n_{c,b} \le K_c`$ (switched) or $`= K_c`$
(fixed), $`K_c`$ the bank size (capacity column when expandable).  A
negative $`q_c`$ is a shunt reactor (it absorbs).  Evaluating
$`\lvert V\rvert^2`$ at $`\underline{v}_i`$ never overstates the
support.

**Voltage margins** (`model_options.ldf_vmin_margin` $= \mu$,
`ldf_vmax_margin` $= \mu^+$).  The bus bounds become
$`(\underline{v}_i + \mu)^2 \le w_i \le (\overline{v}_i - \mu^+)^2`$.
$`\mu^+`$ covers the series-loss term $`|z|^2\ell \ge 0`$ of the exact
DistFlow drop, which lifts the AC voltages above the LinDistFlow ones.  It covers the
optimism of the lossless drop; the
[gtopt2opendss](../scripts/opendss2gtopt.md#gtopt2opendss-and-ac-validation) `--tighten` step instead
raises $`\underline{v}_i`$ by the LinDistFlow-minus-AC gap of a solved
case, bus by bus, before a re-solve.

**Isolated buses** (`model_options.ldf_isolated_bus_mode`, default
`"drop"`).  At LP build the buses are grouped into islands over every
in-service line.  An island with no voltage source (no bus with
`reference_voltage` / `reference_theta`, no generator, no DC-zone bus
of the mixed model) has no defined voltage, the Matpower / PowerModels
isolated bus (type 4).  Under `"drop"` its buses keep the active
balance, so their load is unserved through `demand_fail` exactly as an
islanded bus of the DC model (§5.6), but get no $`w_n`$ column, no
voltage bounds and no reactive balance, and their lines no voltage-drop,
reactive-flow or charging rows.  One warning gives the count and up to
ten bus names.  `"keep"` (legacy) builds the full rows: an isolated bus
with $`\underline{v}_n > 0`$ and a shunt $`B_n \ne 0`$ (or a reactive
load) needs $`B_n w_n = 0`$ (or a reactive source) and the LP is
infeasible.

**Scope.**  Balanced single-phase equivalent (see
[opendss2gtopt](../scripts/opendss2gtopt.md) for the reduction of
OpenDSS circuits).  The series losses $r(P^2+Q^2)/V^2$ are neglected in
the voltage and reactive rows; the active-power loss modes of §5.5
still apply.  Voltages are exact on a radial feeder up to that loss
term (typically a few 0.1 % of $\lvert V\rvert$ on the IEEE test feeders).

**Inverter capability** (`Generator.q_capability_pu` $`= \kappa`$,
`s_rating_pu` $`= \sigma`$, opt-in).  With $`C`$ the generator capacity
(the fixed value, or the expansion column $`C_t`$ — so the capability
grows with what is built) and $`a_b`$ the block availability
($`1 - `$ `outage_fraction`):

```math
-\kappa\, a_b C \le q_{g,b} \le \kappa\, a_b C, \qquad
\cos\theta_k\, p_{g,b} + \sin\theta_k\, q_{g,b} \le \sigma\, a_b C,
\quad \theta_k = 2\pi k / n
```

($`n`$ = `mva_polygon_sides`, 8 when < 3).  With a fixed `power_factor`
and only $`\sigma`$, $`q = \rho\, p`$ and the polygon caps $`p`$.  An
inverter block is never elided at $`p_{\max} = 0`$ (reactive support at
night).

**Volt-var droop** (`Generator.volt_var` $`= \{v_r, k, \delta\}`$).  With
$`d_b = (w_{n,b} - v_r^2)/(2 v_r)`$ the first-order voltage deviation:

```math
q_{g,b} = -k\, a_b C\, d_b \qquad (\delta = 0, \text{ linear})
```

and with a dead band $`\delta > 0`$: $`d_b = m_b + e^+_b - e^-_b`$,
$`\lvert m_b\rvert \le \delta`$, $`q_{g,b} = -k a_b C (e^+_b - e^-_b)`$,
$`e^\pm_b \le M z^\pm_b`$, $`m_b \ge \delta(2z^+_b - 1)`$,
$`m_b \le -\delta(2z^-_b - 1)`$, $`z^\pm_b \in \{0, 1\}`$, $`M`$ from the
bounds of $`w`$.  $`C`$ must be fixed (the droop is bilinear in an
expansion column).  The capability bounds still hold, so a droop that
would exceed them limits $`w`$: pick $`k`$ so it saturates at or beyond the
voltage limits.  Optimal $`q`$ within the capability (no droop) is the
upper bound of what any volt-var curve can achieve.

**Prosumer tie.**  A prosumer bus joined to the grid bus by a line with
$`r = x = 0`$ has $`w_p = w_g`$ and one signed lossless flow bounded by
$-$`tmax_ba` (export) and `tmax_ab` (import); no simultaneous import
and export can appear.  The MVA polygon of a line uses the larger of the
two directional ratings, so an export limit above the import limit is
not capped by the polygon.

**AC check and sequential LP** (`model_options.ldf_ac_check`).  After
the solve, every block is checked by an in-process AC power flow of the
same balanced network ([`ac_power_flow.hpp`](../../include/gtopt/ac_power_flow.hpp)):
per unit on 1 MVA, branch $`a \to b`$ an ideal tap $`t:1`$ at $a$ and
$`z = (r + jx)/V^2`$; constant-PQ bus loads read from the balance rows
(a row
$`\sum_{\text{other}} + \sum_{\text{line}} + \beta_i w_i + q_c\kappa n = D_i + c_i`$,
$c_i$ the booked line-loss constants, gives the AC load
$`\sum_{\text{line}} + \beta_i w_i + q_c\kappa n - c_i`$), shunts
$`\beta_i\lvert V_i\rvert^2`$, capacitors $`q_c n \lvert V_i\rvert^2`$,
taps $`t = \sqrt{w_a / y}`$, line status from the switch / build columns.
Radial networks use the backward/forward sweep; non-tree lines (loops of
closed lines) are broken and compensated by loop currents updated from
the breakpoint Thévenin matrix (Shirmohammadi et al. [TPWRS 3(2),
1988]); polar Newton-Raphson is the fallback (`ldf_ac_method`).  A
fractionally built line (LP relaxation) has no AC image: by default its
admittance is scaled by the built fraction $\alpha$ (an approximation,
warned), or the block is skipped (`ldf_ac_fractional = "skip"`).

Every operating point of the solution is checked: each (scenario, stage,
block) gets its own AC network from the same LP solution (generation,
served load P/Q, storage, the stage's built candidates and switch
states).  Per stage the spanning tree and loop set are built once
(`acpf::Solver`), each block is warm-started from the previous one, and
the blocks are solved in parallel over contiguous chunks
(`ldf_ac_threads`); `ldf_ac_block_stride` > 1 samples blocks for quick
runs only.  The AC flow takes the LP's P injections as given, so the
AC-minus-LinDistFlow loss mismatch $`\lambda`$ must be taken by
someone: the reference bus (`ldf_ac_slack = "single"`, the default for a
radial feeder: the substation), or every bus $i$ by participation
$`k_i \propto \sum_{g \in i} \omega_g`$ with
$`\omega_g = \overline{p}_g - p_g`$ (`headroom`), $`\overline{p}_g`$ (`pmax`) or the headroom of the
block's marginal units, those strictly inside their bounds (`marginal`),
adding $`\lambda`$ as a Newton unknown with the slack bus's P equation.
The per-unit redistribution $`\lambda\,\omega_g/\sum\omega`$ is reported
per block and flagged when $`p_g`$ plus its share leaves
$`[\underline{p}_g, \overline{p}_g]`$; the slack bus's AC reactive need is
checked against its units' $`[\underline{q}, \overline{q}]`$.

In `slp` mode, with $`\ell_{l,b} = \lvert I_{l,b}\rvert^2`$ [p.u.] of the
AC point of iterate $k$ (under-relaxed by $\theta$ = `ldf_slp_damping`:
$`\ell^{k} \leftarrow \theta \ell_{AC} + (1-\theta)\ell^{k-1}`$), the rows
of iterate $k+1$ become the full DistFlow equations frozen at $\ell^k$:

```math
w_b = \frac{w_a}{t^2} - \frac{2(rP + xQ)}{V^2} \pm \lvert z\rvert^2 \ell^k ,
\qquad
P^{loss} = r\,\ell^k,\quad Q^{loss} = x\,\ell^k
```

(sign $+$ and losses at $b$ when the AC power arrives at $b$, $-$ and at
$a$ otherwise; the active loss is the AC level minus the loss model's own
loss at iterate $k$, so §5.5's PWL still prices marginal losses; the
model's own loss includes the active draw of the reactive-loss secants
of `ldf_q_loss_segments`, so the converged point books the AC loss
$`r\,\ell`$ exactly once; their sending-end half is moved to the
receiving end, so the flow $`P`$ of the drop row stays the AC sending
power; the reactive loss is $`x\,\ell`$ minus the reactive loss the LP
books itself, and the flow column $`Q`$ is no loss: at the DC end of a
boundary branch, which has no reactive balance row, it appears in one
row only) and the
capacitor coefficient is $`q_c\lvert V^k_i\rvert^2`$ instead of
$`q_c\underline{v}_i^2`$.  The same terms are the input fields
`Line.ldf_drop_offset`, `Line.ldf_{p,q}loss_{a,b}` and `Capacitor.ldf_vsq`
used by the external loop `gtopt2opendss slp` (OpenDSS as the oracle).
Optionally $`\lvert w_i - w_i^k\rvert \le \Delta`$ (`ldf_slp_trust_region`,
halved when the error does not improve).  Integer columns are fixed at
the first MIP solution (`ldf_slp_fix_integers`).  Stop when
$`\max\lvert\sqrt{w} - \lvert V_{AC}\rvert\rvert`$ < `ldf_slp_tolerance`
and the objective moves less than `ldf_slp_obj_tolerance` (relative).
A fixed point of the iteration is an AC-feasible dispatch.

**Calibrated coefficients** (`ldf_calibrate`, after Taheri, Gupta and
Molzahn, "Calibrated LinDistFlow", IEEE Trans. Smart Grid 17(2):1029-1042,
2026, [doi:10.1109/TSG.2025.3630047](https://doi.org/10.1109/TSG.2025.3630047)).
Per line and stage, the AC samples of the blocks,
$`d_b = \lvert V_a\rvert^2/t^2 - \lvert V_b\rvert^2`$ against the flows
$`(P_b, Q_b)`$, fit

```math
\min_{\alpha,\beta,\gamma} \sum_b (d_b - \alpha P_b - \beta Q_b - \gamma)^2
 + \lambda\big((\alpha - 2r)^2 + (\beta - 2x)^2\big)
```

($\lambda$ = 1e-6 of $`\sum P^2 + Q^2`$: fixed power factor loads make
$P$ and $Q$ collinear) and the drop rows become
$`w_a/t^2 - w_b = \alpha P + \beta Q + c_b`$, $`c_b = d_b - \alpha P_b
- \beta Q_b`$.  The constants keep every AC sample exact; the fitted
slopes give the LP the AC voltage sensitivity to the flows (the loss
term's growth with the flow), which the plain 2r, 2x lack.  Lines with
fewer than three AC samples in the stage keep the uncalibrated terms.

### 5.6 ter AC Validation of the DC Dispatch

`model_options.ac_check` ∈ {`report`, `derate`} (monolithic,
`network_model = "dc"`).  No LP row is added in `report`; the LP is
solved as in §5.6 and each (scenario, stage, block) $b$ is then checked
by a full AC power flow at the LP dispatch.

**Network.**  Per unit on 1 MVA: a line of `voltage` $V_\ell$ [kV] has
$`z_\ell = (r_\ell + j x_\ell)/V_\ell^2`$ (Ω/kV²), a line without voltage
$`z_\ell = (r_\ell + j x_\ell)/S_{\text{base}}`$ (p.u. on
`ac_check_base_mva`).  π model with charging $`b_\ell`$ = `shunt_q` and a
complex tap $`a_\ell = t_\ell e^{j\phi_\ell}`$ on the from side:

```math
Y_{aa} \mathrel{+}= \frac{y_\ell + j b_\ell/2}{\lvert a_\ell\rvert^2},\quad
Y_{bb} \mathrel{+}= y_\ell + j b_\ell/2,\quad
Y_{ab} \mathrel{+}= -\frac{y_\ell}{\bar{a}_\ell},\quad
Y_{ba} \mathrel{+}= -\frac{y_\ell}{a_\ell}
```

($`y_\ell = 1/z_\ell`$; the MATPOWER branch model).  A line enters when
it is in service in $b$, has a reactance, and is built (installed
capacity, or the capacity column $> 10^{-6}$; the fixed-$X$ KVL of §5.6
makes a built candidate a full circuit).  A line without reactance is
a DC link.

**Injections.**  The active injection at bus $n$ is read from the
balance row (§5.1) by removing the AC lines' own terms:
$`P_n = -\sum_{\ell \ni n} \sum_k c^{(n)}_{\ell k} x^\star_{\ell k}`$ over the
line's flow, loss and segment columns $`x_{\ell k}`$; this is
generation − served load − storage charge ± DC links, exactly as the
LP balances it.  The DC loss of the line is
$`L^{DC}_\ell = -\sum_k (c^{(a)}_{\ell k} + c^{(b)}_{\ell k}) x^\star_{\ell k}`$.
Reactive load: $`\hat{Q}_{d,b}\, \ell^\star_d / \overline{\ell}_{d,b}`$
(`qload`) or $`\rho_d \ell^\star_d`$; a PQ unit at $`\rho_g p^\star_g`$.
Shunts: `Bus.shunt_q` and the capacitor steps $`n_c q_c \lvert V\rvert^2`$.

**Buses.**  A bus with a unit with `vset` (and a generation column in
the block) is PV at $`\hat{v}`$; the others PQ.  Per AC island one
slack: the `reference_theta` bus, else the PV bus with the largest
$`\sum \overline{p}_g`$, else the bus with the most generation; its
$\lvert V\rvert$ is `vset` or `Bus.reference_voltage` (1 when unset).

**Solution.**  Newton–Raphson in polar form with a sparse LU on a
minimum-degree ordering.  The AC losses exceed the DC ones; with
`ac_check_slack = headroom` / `pmax` the mismatch $`\Delta P`$ is
distributed, $`\Delta p_g = \pi_g \Delta P`$, with
$`\pi_g \propto \overline{p}_g - p^\star_g`$ or $`\overline{p}_g`$ over the
island's dispatched units (an extra unknown $\lambda$ with the slack
angle fixed); `single` leaves it at the slack bus.  Units pushed past
$`[\underline{p}_g, \overline{p}_g]`$ are flagged.

**Q limits** (`ac_check_q_limits`).  After convergence every PV bus
whose reactive need is outside $`[\sum \underline{q}_g, \sum \overline{q}_g]`$
(`qmin`/`qmax`, else $`\pm\sqrt{S_g^2 - p_g^2}`$ from `smax`) is
switched to PQ at the violated limit — all at once, without switching
back (MATPOWER `ENFORCE_Q_LIMS = 1`) — and the flow re-solved, until no
PV bus violates.

**Switched shunts** (`ac_check_shunt_control`).  A switched bank with a
`vmin_pu`/`vmax_pu` band starts at zero steps; after each solve a bus
outside the band gets one step more (below) or less (above), within
$`[0, K_c/\lvert q_c\rvert]`$, until no bank moves.

**Report.**  Per block: convergence, iterations, $\lvert V\rvert$ range and
bus / unit voltage-band breaches,
$`S_\ell = \max(\lvert S_{ab}\rvert, \lvert S_{ba}\rvert)`$ (terminal powers, charging included) against
`smax` (else $`\max(\overline{f}_{ab}, \overline{f}_{ba})`$ as MVA,
flagged), AC vs DC losses, Q-limit switches and the slack share of
every unit.

**Derate** (`ac_check = derate`).  Iteration $k$ sets, per line and
block,

```math
\lvert f_\ell \rvert \le \sqrt{S_\ell^2 - (Q^{AC,k}_\ell)^2},
\qquad
\text{(balance of the receiving bus)} \mathrel{-}= L^{AC,k}_\ell - L^{DC,k}_\ell
```

(the reactive flow takes its share of the MVA rating; the AC losses
the DC model misses are a fixed withdrawal) and re-solves the LP, until
the limits and booked losses move less than `ac_check_derate_tolerance`
or after `ac_check_iterations` re-solves.  After the first iteration
the applied values move only a share $\alpha$ of the way to the new
targets, $`x^{k+1} = x^k + \alpha (x^{\star} - x^k)`$ ($\alpha$ =
`ac_check_derate_damping`, halved while the change grows); an
iteration whose LP is infeasible is rolled back to the last solved
bounds and the loop stops.  It is a fixed-point heuristic (a
sequential LP on the flow limits), not an AC-OPF.  For an expandable
line the limit enters its capacity rows,
$`C_\ell - f_\ell \ge C^{\star}_\ell - \sqrt{(C^{\star}_\ell)^2 - Q_\ell^2}`$
at the built
$`C^{\star}_\ell`$, so more expansion still relieves it.

A block where Newton fails is reported AC-infeasible with the largest
$P$/$Q$ mismatch of the best iterate, its bus, and that iterate's
lowest $\lvert V\rvert$.

### 5.6 quater Preventive N-1 Security (Contingency Screening)

`model_options.contingency_mode` ∈ {`report`, `preventive`, `corrective`}
(monolithic, `network_model = "dc"`; default `off` leaves the LP
unchanged).  The contingency list is the `contingency_array` (§ input
data), plus every AC branch with `contingency_auto` ∈ {`lines`, `all`}
(optionally only those with `Line.voltage` ≥ `contingency_min_kv`), and
every generator with `pmax` > 0 with `contingency_auto` ∈ {`generators`,
`all`} (`report` and `corrective` only).  A contingency $c$ trips the
branch set $K_c$ (one branch: N-1; several: an N-k group such as a
double circuit) and/or the generator set $\mathcal{G}_c$.

**Factors.**  For the in-service AC branches of a block (topology
$\mathcal{L}^0$), with $`b_\ell = V_\ell^2 / (\tau_\ell X_\ell)`$ the
branch susceptance of §5.6 and $\tilde B$ the bus susceptance matrix
with one reference bus per island (the `reference_theta` bus, else the
lowest bus) removed:

```math
\Phi_{m,k} = b_m\,(y^{(k)}_{a_m} - y^{(k)}_{b_m}),\qquad
\tilde B\, y^{(k)} = e_{a_k} - e_{b_k},\qquad
\Gamma_{m,K} = \Phi_{m,K}\,(I - \Phi_{K,K})^{-1}
```

($\Phi_{m,k}$: the flow on $m$ per MW sent from $a_k$ to $b_k$; for one
branch $`\Gamma_{m,k} = \Phi_{m,k}/(1 - \Phi_{k,k})`$, the LODF).  Only
the columns of the outaged branches are computed, one sparse solve each
(builtin sparse LU, minimum-degree order).  One factorisation is kept
per distinct topology (stage and in-service set) and the factors per
outage set.  A phase shift is a fixed injection pair and leaves
$\Gamma$ unchanged, also on a zero-impedance tie: `report` and
`preventive` only use flow changes.  DC links (no reactance) are injections: they are
neither outaged nor monitored.  Zero-impedance ties merge their buses
and are neither outaged nor monitored.  An outage set with a singular
$I - \Phi_{K,K}$ splits an island; it is skipped with a warning
(`contingency_islanding = skip`, default) or rejected (`error`).

**Row C81.**  For a contingency $c$, a monitored line $m \notin K_c$
(`Line.monitored` ≠ false, or $m$ in `Contingency.monitored` when that
list is set; a finite post-contingency limit) and a block
$(s, t, b)$ selected by the screening:

```math
-\overline{F}^{c,ba}_{m,t,b}
\;\le\;
f_{m,s,t,b} + \sum_{k \in K_c} \Gamma_{m,k}\, f_{k,s,t,b}
\;-\; z^{+}_{c,m} + z^{-}_{c,m}
\;\le\;
\overline{F}^{c,ab}_{m,t,b}
\qquad \text{(C81)}
```

with $f = f^+ - f^-$ the net flow columns (the segment sums under
`piecewise_direct`, the signed column under `tangent_signed_flow`).
The row uses only flow columns, so it is the same under `node_angle`
and `cycle_basis`.  With losses the post-contingency flow is the
lossless DC estimate on the net flow.  The slacks $`z^{\pm} \ge 0`$
exist only when a penalty is given (`Contingency.penalty`, else
`contingency_penalty`); they cost $`\pi_s \delta_t \Delta_b\, c^{\text{ctg}}`$
like any other block cost.  Without a penalty the row is hard.

**Post-contingency rating.**  `contingency_rating` (or
`Contingency.rating`) ∈ {`normal`, `lte`, `ste`}, default `ste`.  Per
line and direction the limit falls back ste → lte → normal:
`ste_rating_ab/ba`, else `lte_rating_ab/ba`, else the base-case hard
limit of §5.5 (the rating parts with the capacity, the emergency cap of
a priced overload band and the DLR rating).  The rows file names the
rating used.  STE / LTE ratings never limit the base case.

**Lazy screening.**  After the solve, every (contingency, monitored
line, block) pair with $\max_k \lvert\Gamma_{m,k}\rvert \ge$
`contingency_lodf_threshold` is checked at the LP flows.  A pair whose
post-contingency flow exceeds its limit by more than
`contingency_tolerance` MW is a violation.  Per block the
`contingency_max_rows_per_round` worst violations (at most one per
monitored line) become C81 rows; the LP is re-solved with dual
simplex (the new rows enter basic, the basis stays valid), and the loop
repeats until no violation remains or after `contingency_max_rounds`
rounds.  A final check always runs and reports the residual
violations.  `contingency_screening = full` adds a row for every
checked pair before the first re-solve; it gives the same optimum (a
reference for tests).  `report` runs the check only and adds no row.

On a MIP (unit commitment) the first solve ends with the integer plan
fixed, for the duals.  The rounds on that LP only collect C81 rows, which
hold for every commitment.  When it is secure, or infeasible with the new
rows, the integers are released and the MIP is re-solved with all rows,
started from the last dispatch, and checked again.  The loop ends only
after a MIP solve, so the commitment is always the optimum of the
secured problem; the MIP solves count as rounds, and one that is still
due at `contingency_max_rounds` is run.  Each has the full solver time
limit; one stopped there keeps its incumbent and the run is reported as
not proven optimal.

**Limit: line switching.**  The topology holds the lines that are in
service in the input (`active`, outages).  The status of a
`LineCommitment` is not read: a line the MIP switches off still counts as
closed in $\Gamma$, so with switchable lines the factors, and the C81
rows, can belong to another topology than the dispatched one.

**Outputs** (per scene and phase, tag `s<scene>_p<phase>`).
`contingency_rounds_*.csv`: per round the violations, rows added, worst
overload, objective and time.  `contingency_summary_*.csv`: counts
(contingencies, monitored lines, topologies, rows, islanding skips),
initial and residual violations, rounds, convergence and the number of
row limits taken from each rating.  `contingency_flows_*.csv`: one line
per added row and per residual violation, led by `contingency, line,
flow, limit, rating_used, loading, dual, violation, binding` (`flow`
the post-contingency flow, `limit` / `rating_used` those of its
direction, `loading` = |flow| / limit, `dual` the row dual in $/MWh —
divided by $`\pi_s \delta_t \Delta_b`$ —, `violation` the MW above the
limit: soft-row slack or residual overload), then the block, the
outaged lines, the pre-contingency flow and both directions' limits and
ratings.

**Corrective mode (C84–C87).**  With `contingency_mode = "corrective"`
(LP only), after the base solve gtopt builds one post-outage DC copy per
active contingency $`c`$ and block $`(s, t, b)`$ (`contingency_copy =
"angles"`), co-optimising the scheduled spinning reserves with the
post-outage recourse (Arroyo & Galiana 2005; Ribeiro et al. 2025).  Let
$`r^{up}_g`$ / $`r^{dn}_g`$ be the up / down active reserve columns of
generator $`g`$ (including `ReserveProvision.demand`, whose up reserve
reduces served load $`d_j`$ down to its floor,
$`r^{up}_d \le d_j - d^{floor}_j`$, and whose down reserve increases it
up to $`l^{max}_j`$).
The served load is the physical one: the sum of every `fail_segments`
tranche column, plus $`l^{max}_j`$ under `demand_fail_rhs_shift`
(Option C, whose column carries $`d_j - l^{max}_j`$; the constant goes to
the right-hand side of the KCL).  For every surviving unit with a
reserve provision:

```math
\begin{aligned}
-r^{dn}_{g} \le \Delta p_{g,c} \le r^{up}_{g},
&\qquad p_{g,c} = p_g + \Delta p_{g,c},\quad g \notin \mathcal{G}_c,
& p_{h,c} &= 0,\quad h \in \mathcal{G}_c, && \text{(C86)}\\
-r^{up}_{d} \le \Delta d_{j,c} \le r^{dn}_{d},
&\qquad d_{j,c} = d_j + \Delta d_{j,c}, & & && \text{(C86b)}\\
\sum_{\ell \in \delta^+(n)} f_{\ell,c} - \sum_{\ell \in \delta^-(n)} f_{\ell,c}
+ \sum_{j \in \mathcal{D}_n} (1 + \lambda_j)\, d_{j,c} - \sum_{g \in \mathcal{G}_n} (1 - \lambda_g)\, p_{g,c} + w_n &= 0,
& f_{\ell,c} &= b_\ell\,(\theta_{a_\ell,c} - \theta_{b_\ell,c} - \varphi_\ell),
& -\overline{F}^{c,ba}_{m} \le f_{m,c} \le \overline{F}^{c,ab}_{m}, & & \text{(C84–C85)}
\end{aligned}
```

The loss factors $`\lambda_g`$ (`Generator.lossfactor`) and
$`\lambda_j`$ (`Demand.lossfactor`) are the ones of the base bus balance,
so the post-outage balance is consistent with it.
$`w_n`$ is every other net withdrawal of the base balance of the bus, kept
at its base value: the line losses at the ends the loss model books them,
battery charge minus discharge, electric compressor motors, converters.
The losses are not recomputed for the post-outage flows (the balance stays
linear); those of a tripped line stay too, so an outage that needs no
redispatch needs no reserve either.
Zero-impedance ties merge their buses into one KCL row per component
(the tie flows cancel); DC links keep a controllable recourse flow
variable and do not merge angles.  $`\varphi_\ell`$ is the phase shift
of the base KVL row, fixed or the scheduled angle column of a controllable
transformer, which holds its base setting after the outage.
Series-compensated branches ($`x_\ell < 0`$) are supported in the angle copy.  Recourse columns
$`\Delta p_{g,c}, \Delta d_{j,c}, \theta_{n,c}`$ carry zero objective
coefficient: reserve capacity is paid on $`r^{up}, r^{dn}`$.  With the
gtopt bus-balance sign convention (`gen − load − outflow = 0`), the dual
$`\pi_{n,c}`$ of component $`n`$'s KCL row gives the nodal security price
$`ps_n = \sum_c \pi_{n,c}`$ and the nodal energy price
$`pe_n = \pi_{n,0} + ps_n`$ (`security_prices_*.csv`).  A bus inactive in the stage
(no base balance row) gets neither a post-outage row nor a price.

**NTSyCS Art. 5-30 window (`contingency_corrective_minutes = τ > 0`).**
When τ > 0 (e.g. 15 min on an hourly UC grid, no need to refine the UC
block duration), two additional sets of constraints apply:

1. **Immediate (`t = 0+`) STE check**: before the recourse acts, only
   the outage and the tripped units' pre-contingency output $`p_h`$ shift
   the flows.  Over the positive-reactance topology (LODF / GLODF
   $`\Gamma_{m,K_c}`$ and unit-injection angle solve
   $`\tilde B u^{(h)} = -e_{n(h)}`$):

   ```math
   -\overline{F}^{\mathrm{STE},ba}_{m}
   \;\le\;
   f_m + \sum_{k \in K_c} \Gamma_{m,k} f_k
   + \sum_{h \in \mathcal{G}_c} (1 - \lambda_h)\, p_h\, b_m\,(u^{(h)}_{a_m} - u^{(h)}_{b_m})
   \;\le\; \overline{F}^{\mathrm{STE},ab}_{m}
   \qquad \text{(C81-STE)}
   ```

   using `contingency_rating` (default `ste`).
2. **Post-window recourse**: (C84) uses `contingency_post_rating`
   (default `lte`, falling back lte → normal per line), and each
   surviving generator's recourse is additionally capped by its online
   `Commitment` ramp rates (the tightest over every active Commitment of
   the unit) over the time the recourse has inside the block,
   $`h_b = \min(\Delta_b, \tau/60)`$ (real block hours):

   ```math
   -\min\!\bigl(r^{dn}_g,\; \mathrm{ramp\_down}_g\,h_b\bigr)
   \;\le\; \Delta p_{g,c} \;\le\;
   \min\!\bigl(r^{up,on}_g,\; \mathrm{ramp\_up}_g\,h_b\bigr) + x^{off}_{g,c},
   \qquad 0 \le x^{off}_{g,c} \le \min\!\bigl(r^{up,off}_g,\; SU_g\bigr).
   \qquad \text{(C86-τ)}
   ```

   $`r^{up,off}_g`$ is the offline (cold) reserve
   (`ReserveProvision.offline`), delivered by starting the unit: it does
   not ride the online ramp and is capped by the start-up envelope
   $`SU_g`$ (`Commitment.startup_ramp`, unbounded when unset).  HVDC /
   DC links keep a free recourse flow within their normal rating, with
   no ramp limit and no losses (a simplification: the link may reverse
   instantly after the outage).

**Not implemented**: SDDP / cascade (rejected), MIP in `corrective`
(rejected), generator contingencies in `preventive`
(rejected; use `corrective` or `report`), immediate LODF check with
negative series reactance (rejected when τ > 0), AC per-contingency NLP
(Phase 3), a phase shift on a zero-impedance tie in `corrective`
(rejected: the merged buses have one angle), `contingency_islanding = shed` outside `corrective` (rejected;
in `corrective`, each island balances with its own reserves, an
`island_shed` deficit slack priced at `demand_fail_cost` and an
`island_spill` surplus slack — generator tripping of an island whose
must-run output exceeds its load — priced at `demand_fail_cost`, or free
under `allow_oversupply`; with τ > 0 the post-window island balance is
built and only the immediate STE check of that outage is skipped, its
LODF being undefined), expansion candidates (rejected).

### 5.6 quinquies Flowgates

A `Flowgate` $k$ limits the signed sum of the flows of its lines
$\mathcal{L}_k$, with coefficients $`a_{k,\ell}`$ (default 1):

```math
\underline{F}_{k,t,b} \;\le\;
\sum_{\ell \in \mathcal{L}_k} a_{k,\ell}\, f_{\ell,s,t,b}
\;-\; \sigma^{+}_{k,s,t,b} \;+\; \sigma^{-}_{k,s,t,b}
\;\le\; \overline{F}_{k,t,b}
\qquad \forall\; k, s, t, b \qquad \text{(C81c)}
```

$`f_{\ell,s,t,b}`$ is the signed flow of the line (A→B positive), written
with the columns its loss model builds (one signed column, two
directions, or their segments).  The limits `min_flow` / `max_flow` [MW]
are per stage and block; an unset side is infinite, and without any side
there is no row.  The slacks $`\sigma^{\pm} \ge 0`$ exist only with
`penalty` $`\rho_k`$ [$/MWh], at the cost $`\rho_k\,\Delta_b`$ weighted as
every other block cost.  A line out of service has no column and counts
as 0.  With `use_single_bus` there are no flows and the row is not built.

With dual $`\mu_k`$ [$/MWh] ($`\mu_k \le 0`$ at the upper limit,
$`\mu_k \ge 0`$ at the lower one), a lossless line under the transport
model has a price difference
$`\lambda_{b(\ell)} - \lambda_{a(\ell)} = -\sum_k a_{k,\ell}\,\mu_k`$ plus
its own limit rent, and the flowgate collects
$`-\mu_k \sum_\ell a_{k,\ell} f_\ell`$ [$/h].
<!-- source: include/gtopt/flowgate.hpp, source/flowgate_lp.cpp -->

### 5.7 Battery / Energy Storage Constraints

Batteries model energy storage with charge/discharge efficiencies and
self-discharge losses (user guide:
[Storage and water values](../storage-and-water-values.md)). The formulation follows the standard linear storage
model used in capacity expansion tools [[4]](#ref4) [[13]](#ref13)
[[14]](#ref14).

#### State-of-Charge (SoC) Balance

For each battery $e$ at each block $b$ within a stage:

```math
e_{e,s,t,b} = e_{e,s,t,b-1} \cdot (1 - \mu_e^h \Delta_b)
\;+\; p_{e,s,t,b}^{\text{in}} \cdot \eta_e^{\text{in}} \cdot \Delta_b
\;-\; p_{e,s,t,b}^{\text{out}} \cdot \frac{\Delta_b}{\eta_e^{\text{out}}}
```

where:
- $\mu_e^h = \mu_e / 8760$ is the hourly self-discharge rate
  (linear convention: a block of $\Delta_b$ hours keeps the fraction
  $1 - \mu_e \Delta_b / 8760$ of the stored energy; compounding only
  appears across consecutive blocks)
- $\eta_e^{\text{in}}$ is the charging efficiency (fraction of input power
  stored)
- $\eta_e^{\text{out}}$ is the discharging efficiency (fraction of stored
  energy delivered)
- $\Delta_b$ is the block duration in hours

With `Battery.offtake` $`o_{e,t,b}`$ [MW] (opt-in) the balance also
subtracts the exogenous withdrawal $`o_{e,t,b}\,\Delta_b`$ (EV driving,
the heat demand of a pre-heating virtual battery); it enters as a
constant on the row and never passes through the bus.

#### Default self-discharge

When a battery leaves `annual_standing_loss` unset, gtopt uses
$\mu_e = \bar\mu = 0.24$ year$^{-1}$, i.e. **2 % per month**
($0.02 \times 12$; $\mu_e^h \approx 2.74 \times 10^{-5}$ h$^{-1}$, so a
730 h block loses exactly 2 % of its stored energy).  The figure is the
self-discharge of the lithium-ion **cell** alone: Battery University
BU-802b [[18]](#ref18) reports ≈ 5 % in the first 24 h, then
1–2 %/month; the Wikipedia "Self-discharge" table [[19]](#ref19) lists
Li-ion at 2–3 %/month; the central estimates of IRENA (2017) are
0.05–0.20 %/day (1.5–6 %/month).  The ≈ 3 %/month that BU-802b adds for
the protection circuit of a small pack and the auxiliary consumption of a
plant (cooling, controls) are not part of it: see
[input-data.md](../input-data.md#battery-self-discharge-default).  The
planning-wide value is `model_options.battery_annual_standing_loss`
(`0` restores the legacy lossless default); an explicit per-battery `annual_standing_loss`,
including `0`, always wins.  Non-lithium storage emitted as a Battery
(pumped hydro) is written with an explicit `annual_standing_loss` by the
converters.  Reservoirs and other storages are unaffected (their
`annual_standing_loss` still defaults to $0$).

Besides physical realism, $\mu_e > 0$ removes part of an LP degeneracy:
with $\mu_e = 0$ and $\eta^{\text{in}} = \eta^{\text{out}} = 1$, any
charge/discharge zig-zag across blocks that returns the SoC to the same
trajectory has zero cost, so the LP admits alternate optima with
arbitrary cycling.  With $\mu_e > 0$ every MWh held in storage decays,
so holding energy longer than needed costs the decayed energy times its
replacement price.  Limits (verified in
`test/source/test_battery_self_discharge.cpp`):

- When the marginal energy in the charging window costs **exactly 0**
  (curtailed solar at $0/MWh), the extra decay and the round-trip losses
  of a zig-zag are replaced by free energy: zig-zag and direct schedules
  still **tie**.  Any strictly positive cost on that energy breaks the
  tie — e.g. a 1 $/MWh VOM on the zero-cost unit penalises a zig-zag that
  cycles $X$ MWh by $`X\,(1/(\eta^{\text{in}}\eta^{\text{out}}) - 1)`$
  dollars (8.64 USD for 80 MWh at $\eta = 0.95$), and a battery
  `discharge_cost` (throughput / degradation cost, default 0) by
  `discharge_cost` · $X$.
  gtopt adds no artificial default penalty: use the physical VOM of the
  zero-cost units or a datasheet degradation cost.
- Same-block simultaneous charge and discharge does not move the SoC, so
  self-discharge never prices it; see the power envelope below.

#### Power Envelope (valid inequality)

By default (`model_options.battery_power_envelope = true`) each battery
converter adds, per block,

```math
\frac{p_{e,s,t,b}^{\text{in}}}{\overline{P}_{e,t,b}^{\text{in}}} +
\frac{p_{e,s,t,b}^{\text{out}}}{\overline{P}_{e,t,b}^{\text{out}}}
\;\leq\; 1
```

(C68; row `Converter/power_envelope`, multiplied by
$\max(\overline{P}^{\text{in}}, \overline{P}^{\text{out}})$ so it stays in
MW), where $\overline{P}$ are the hard per-block bounds of the synthetic
charge demand / discharge generator.  It is valid for any inverter that
shares one rating between directions and cuts the vertex where a lossy
battery charges and discharges simultaneously at full power to burn
surplus energy at zero or negative prices.  Partial simultaneous
operation inside the envelope remains LP-feasible — only binaries
($u^{\text{in}} + u^{\text{out}} \le 1$, `Battery.commitment` with
`exclusive_charge_discharge`, the default) remove it entirely.  With an expandable
converter capacity the existing row
$p^{\text{in}} + p^{\text{out}} \le \text{capacity}$ is the linear valid
inequality for the variable rating; the envelope uses the fixed column
bounds, so both stay valid.  The row is skipped when one direction has
no rating ($\overline{P} \le 0$ or unbounded) or when the `pmin_*`
floors force a point outside the envelope.

#### Charge Capped by a Co-located Plant (`charge_source`)

A battery with `charge_source` $g$ may charge only from that plant's
output in the same block (AC-coupled hybrid; PLEXOS `CRCA_<battery>`,
PLP `DCMod = 1`):

```math
p_{e,s,t,b}^{\text{in}} - p_{g,s,t,b} \;\leq\; 0
\qquad \forall\; s, t, b \qquad \text{(C81a)}
```

(row `Battery/charge_source`).  Both units keep their own buses: the
plant injects $p_g$ into its bus and the battery draws
$p^{\text{in}}$ from its own, unlike `source_generator`, which moves the
plant onto an internal bus behind the battery.  When $g$ is inactive or
has no column in a block the row reads $p^{\text{in}} \le 0$.  Under
`lossless` the row is rewritten on the signed flow like any row on the
closed charge column.

#### Simultaneous Charge and Discharge under Negative Prices

Without `commitment` the battery is a pure LP and nothing forbids
$`p^{\text{in}}_b\,p^{\text{out}}_b > 0`$.  A same-block overlap
$o_b = \min(p^{\text{in}}_b, p^{\text{out}}_b)$ draws $o_b$ from the bus,
returns $o_b$ and removes $`o_b\,(1/\eta^{\text{out}} - \eta^{\text{in}})\,\Delta_b`$
from the store, so compared with the exclusive schedule of the same net
bus flow it **burns**

```math
L_b \;=\; o_b \,\Bigl(\frac{1}{\eta^{\text{out}}} - \eta^{\text{in}}\Bigr)\,\Delta_b
\quad\text{[MWh]}
```

(a fictitious load at the bus).  Prat, Lusby & Pinson [[51]](#ref51)
characterise when the LP relaxation does this, for $\eta < 1$:

- only in periods with price $\le 0$; at price $0$ an exclusive
  alternative optimum exists (their Corollary 1);
- in a negative-price period it happens in **every** optimum unless the
  store net-charges or net-discharges at its maximum rate there
  (Lemma 1);
- a priori, the relaxation is inexact when the store is shorter than
  the period in both directions, $(\overline{E}-\underline{E})/(\eta^{\text{in}}\overline{P}^{\text{in}}) < \Delta$
  and $\eta^{\text{out}}(\overline{E}-\underline{E})/\overline{P}^{\text{out}} < \Delta$
  (Corollary 2 — common with multi-hour planning blocks), or when the
  longest run of $\bar n$ negative prices can fill the store,
  $`\underline{E} + \bar n\,\Delta\,\eta^{\text{in}}\overline{P}^{\text{in}} > \overline{E}`$,
  and no exclusive pattern ends that run exactly full (Theorem 1).

**No exact LP fix in the power space.**  The exclusive set
$`\{p^{\text{in}} p^{\text{out}} = 0\}`$ is non-convex and its convex hull in
the $(p^{\text{in}}, p^{\text{out}})$ plane is exactly the power envelope
triangle above, so no linear inequality in the powers alone does better.
Tighter LPs need the state of charge.  Elgersma et al. [[52]](#ref52)
give the single-period convex hull (their TO-MIP, Theorem 1): the
envelope plus the two facets "charge alone must fit" / "discharge alone
must fit".  Morales [[53]](#ref53) extends them to multi-period facets of
the full hull — an $O(T^2)$ family with SoC-reachability recursions, not
a cheap per-block row — and even the full storage hull is exact only for
a stand-alone price-taker; embedded in a system LP only the binaries
guarantee exclusivity.

**Energy envelope (opt-in, `model_options.battery_energy_envelope`).**
gtopt emits the single-period facets of [[52]](#ref52), written with the
balance row's own self-discharge factor $a_b = 1 - \mu^h\Delta_b$:

```math
a_b\, e_{b-1} + \eta^{\text{in}}\Delta_b\, p^{\text{in}}_b \;\le\; U_b,
\qquad U_b = \max\bigl(\overline{E}_b,\; a_b\,\overline{e}_{b-1}\bigr)
```

```math
a_b\, e_{b-1} - \frac{\Delta_b}{\eta^{\text{out}}}\, p^{\text{out}}_b \;\ge\; L_b,
\qquad L_b = \min\bigl(\underline{e}_b,\; a_b\,\underline{e}_{b-1}\bigr)
```

(rows `Battery/envelope_up` and `Battery/envelope_dn`, where $`\overline{e}`$,
$`\underline{e}`$ are the column bounds in force, $`e_{b-1}`$ is the previous
block's level or the stage's initial-energy column).  Validity: with
$`p^{\text{out}}_b = 0`$ the first row is the balance $`e_b \le \overline{E}_b`$,
with $`p^{\text{in}}_b = 0`$ it reads $`a_b e_{b-1} \le a_b\overline{e}_{b-1}`$;
the second row symmetrically — so every exclusive schedule satisfies both
and the LP optimum can only move toward the MIP one.  Without
self-discharge and with constant bounds they are exactly (4a)/(4b) of
[[52]](#ref52).  With an expandable store the in-stage up-row uses the
capacity column instead of $U_b$ ($a_b e_{b-1} \le e_{b-1} \le$
capacity).  Their sum implies the effective-rate envelope
$\eta^{\text{in}}\Delta p^{\text{in}} + \Delta p^{\text{out}}/\eta^{\text{out}} \le U_b - L_b$
($= \overline{E} - \underline{E}$ for constant bounds),
so in the Corollary 2 regime of [[51]](#ref51) a block that starts at a
bound (e.g. empty at the start of a negative run) gets the exclusive
optimum.  They do **not** remove an overlap that starts from an interior
level with room in both directions (the point is a convex combination of
two exclusive single-period schedules); use `Battery.commitment` (mode
binaries + $u^{\text{in}} + u^{\text{out}} \le 1$) when exclusivity must
be exact.  Cost: two rows per battery and block; the banded (point-stage)
integration already emits the interval form of the same rows.

**Single mode binary (opt-in, `Battery.mode_binary` /
`model_options.battery_mode_binary`).**  Exact exclusivity with ONE
integer per battery and block, $`z_b \in \{0,1\}`$ (column
`Converter/mode`, $z_b = 1$ = discharge mode):

```math
p^{\text{out}}_b \;\le\; \overline{P}^{\text{out}}_b\, z_b
```

```math
p^{\text{in}}_b \;\le\; \overline{P}^{\text{in}}_b\,(1 - z_b)
```

(rows `Converter/mode_discharge` and `Converter/mode_charge`), where
$\overline{P}$ are the hard per-block bounds of the synthetic
discharge generator / charge demand.  Idle
($p^{\text{in}} = p^{\text{out}} = 0$) is feasible for either $z_b$.
For a battery **without minimum levels** this is exactly the
exclusivity of the two-binary form
($u^{\text{in}} + u^{\text{out}} \le 1$,
$p^{\text{in}} \le \overline{P}^{\text{in}} u^{\text{in}}$,
$p^{\text{out}} \le \overline{P}^{\text{out}} u^{\text{out}}$):
substituting $u^{\text{out}} = z$, $u^{\text{in}} = 1 - z$ maps every
feasible point of one onto the other, at half the integers — the same
reason only $u$ of the unit-commitment triple $(u, v, w)$ needs to be
integral.  With **minimum levels** one binary is not enough: idle needs
both modes "off", and
$p^{\text{in}} \ge \underline{P}^{\text{in}} u^{\text{in}}$,
$p^{\text{out}} \ge \underline{P}^{\text{out}} u^{\text{out}}$ need
three states (charge / discharge / idle), so positive `pmin_charge` /
`pmin_discharge` require `Battery.commitment` (two binaries) and are
rejected with `mode_binary`, as is `mode_binary` together with
`commitment`.  The column is integer only where commitments are integer:
relaxed in continuous phases (SDDP forward / backward LPs, cut
generation, `relax_integers` clones, LP-relaxed solves), omitted under
`skip_commitment` and a no-op under one signed flow (`lossless`,
`flow_mode = single`), where nothing is left to exclude.  The global
option applies to every battery that leaves `mode_binary` unset and has
neither a mode commitment nor a positive floor; an explicit per-battery
value always wins.

*Duals.*  After a MIP the fixed-integer pricing LP (`pricing_mode =
fixed`) holds $z$ at the incumbent; `Converter/mode_discharge_dual` and
`Converter/mode_charge_dual` are the duals of the two rows there.  A
nonzero value marks a block whose bus price is conditional on the fixed
mode — the arbitrage rent the mode blocks (e.g. the discharge rent of a
negative-price block where the battery charges).  Zero in both rows: the
price would be the same with the mode free.

**Post-solve check (default on, `model_options.battery_simultaneity_check`).**
After the solve each battery block with
$o_b > $ `battery_simultaneity_tol` (default $10^{-4}$ MW) is counted;
the log reports per battery the flagged blocks, $\sum o_b \Delta_b$,
$\sum L_b$ and the three worst blocks, and the output gets
`Battery/simultaneous_sol` ($o_b$, MW) and `Battery/simultaneous_loss_sol`
($L_b$, MWh) for the flagged blocks only.  Report-only: the dispatch is
unchanged.  Join with the bus `balance` dual to see the (negative) price
of each flagged block.

#### Throughput Cost $\varepsilon_b$ (`battery_cost_eps`)

Every battery adds to the objective, per block,

```math
\varepsilon_e \, \Delta_b \, c_{s,t,b} \,
\bigl(p_{e,s,t,b}^{\text{in}} + p_{e,s,t,b}^{\text{out}}\bigr)
```

on its charge (`finp`) and discharge (`fout`) columns, with the same
probability / discount / `scale_objective` factor $c_{s,t,b}$ as any
energy cost.  $\varepsilon_e$ is `Battery.cost_eps`, else
`model_options.battery_cost_eps` (default $0$, off: cost-free flows;
0.1 \$/MWh, as the line `loss_thermal_cost`, is recommended to suppress
simultaneous charge/discharge under negative prices).  It is the battery
analogue of the line loss guard: a charge + discharge cycle of $x$ MWh
(round-trip efficiency $\eta_{rt} = \eta^{\text{in}}\eta^{\text{out}}$)
withdraws $(1-\eta_{rt}) x$ from the bus and earns
$-\pi (1-\eta_{rt}) x$ at bus price $\pi$, against a cost
$\varepsilon_e (1+\eta_{rt}) x$, so simultaneous cycling stops being
profitable while

```math
\pi \;>\; -\,\varepsilon_e \,\frac{1+\eta_{rt}}{1-\eta_{rt}}
```

($-0.95$ \$/MWh at $\eta_{rt} = 0.81$; never profitable at
$\eta_{rt} = 1$).  Below that price the LP may still burn energy
through the losses (Prat, Lusby & Pinson 2025); `Battery.commitment`
removes it exactly.  The cost also breaks the zero-cost
charge/discharge degeneracy; ordinary arbitrage (charge at $\pi_1$,
discharge at $\pi_2$) needs
$\pi_2 - \pi_1/\eta_{rt} > \varepsilon_e (1+\eta_{rt})/\eta_{rt}$
instead of $> 0$ (about 0.22 \$/MWh at $\eta_{rt} = 0.81$).

#### Single-Flow Formulation (`battery_flow_mode = single`)

`model_options.battery_flow_mode` (per battery `Battery.flow_mode`)
selects how charge and discharge enter the LP:

- `split` (default) — the model above: two non-negative columns
  $p^{\text{in}}, p^{\text{out}}$ coupled to the bus by the synthetic
  Generator / Demand / Converter, the SoC equality, the power envelope
  and the simultaneity machinery above.  Unchanged by this option.
- `single` — one free signed column per battery and block,

```math
-\overline{P}^{\text{in}}_{e,t,b} \;\le\; p_{e,s,t,b} \;\le\;
\overline{P}^{\text{out}}_{e,t,b}
\qquad (p > 0:\ \text{discharge})
```

  (bounds from `pmax_charge` / `pmax_discharge`), entering the balance of
  `Battery.bus` with coefficient $+1$ — no Generator, Demand, Converter
  or Commitment is synthesised.  The SoC equality becomes the two rows

```math
e_{e,s,t,b} \;\le\; a_b\, e_{e,s,t,b-1} - \Delta_b\, p_{e,s,t,b}/\eta^{\text{out}}
\qquad
e_{e,s,t,b} \;\le\; a_b\, e_{e,s,t,b-1} - \Delta_b\, \eta^{\text{in}}\, p_{e,s,t,b}
```

  (`energy_balance` and `energy_balance_c`; $a_b$ the self-discharge
  factor, the exogenous `offtake` on the right-hand side as in the split
  row).  Together they read
  $e_b \le a_b e_{b-1} - \Delta_b \varphi(p_b)$ with the exact SoC drop

```math
\varphi(p) = \max\!\left(\frac{p}{\eta^{\text{out}}},\ \eta^{\text{in}} p\right)
= \alpha\, p + \beta\, |p|,
\qquad
\alpha = \tfrac12\!\left(\tfrac{1}{\eta^{\text{out}}} + \eta^{\text{in}}\right),
\quad
\beta = \tfrac12\!\left(\tfrac{1}{\eta^{\text{out}}} - \eta^{\text{in}}\right) \ge 0 .
```

**Why no $|p|$ column.**  Writing the equality with an auxiliary
$v \ge \pm p$, $e_b = a_b e_{b-1} - \Delta_b(\alpha p + \beta v)$, is
exactly the split model after the change of variables
$p^{\text{out}} = (v+p)/2$, $p^{\text{in}} = (v-p)/2$: $v > |p|$ is
simultaneous charge + discharge.  `single` drops $v$ (two columns become
one, one equality becomes two inequalities); the price is that the slack
of the tighter row is energy thrown away.

**Exactness.**  The relaxation is exact whenever spilling stored energy
never pays — with non-negative prices (buy price over $\eta^{\text{in}}$
at least the sell price times $\eta^{\text{out}}$; the storage model of
Al Taha & Bitar [[54]](#ref54) is convex under such conditions).  It is
the same family of sufficient conditions as the exact-relaxation results
for storage-concerned economic dispatch of Duan et al.
[[55]](#ref55).  Under negative prices the LP can raise its bus
withdrawal by charging into a full store and spilling — the
storage analogue of phantom line losses (`loss_thermal_cost`) and of split's
simultaneous charge + discharge.

**Features not representable** with one signed column are rejected by
`validate_planning` (never silently degraded): the multi-element
definition (no `bus`), `source_generator`, `commitment` and battery-mode
Commitments, non-zero `pmin_charge` / `pmin_discharge`,
`charge_cost` / `discharge_cost`, `max_cycles_day`, native BESS reserve
rows (`reserve_*`) and ReserveProvisions on `<battery>_gen`, power-axis
expansion (`power_*`, `energy_power_ratio`), and banded
`storage_integration` (the two rows bound $\varphi$ of one block; a
banded row mixes neighbouring blocks).  A user constraint / PAMPL reference to the absent
`<bat>_gen`, `<bat>_dem`, `<bat>_conv`, `uc_<bat>_gen` or to
`battery.charge` / `battery.discharge` fails at build with an error naming
the battery and the mode; the signed flow is `battery("<bat>").flow`.
`battery_energy_envelope` and the simultaneity check are moot.  State
variables, `cycle_close`,
`daily_cycle`, periodic storage, energy expansion, `offtake` and
self-discharge act on the energy columns and are unchanged.  Outputs keep
the split schema: `Battery/finp_sol` $= \max(-p, 0)$,
`Battery/fout_sol` $= \max(p, 0)$, plus `Battery/flow_sol` ($p$) and the
`energy_balance_c` dual.

**Throughput cost under `single`.**  When the effective
$\varepsilon_e$ (`Battery.cost_eps`, else `battery_cost_eps`) is
positive, each block gets one auxiliary column $u_{e,s,t,b} \ge 0$
(`throughput`) and two rows (`throughput_pos`, `throughput_neg`)

```math
u_{e,s,t,b} \;\ge\; p_{e,s,t,b}, \qquad
u_{e,s,t,b} \;\ge\; -\,p_{e,s,t,b},
\qquad \text{cost } \varepsilon_e\,\Delta_b\,c_{s,t,b}\,u_{e,s,t,b} .
```

$u$ enters no other row, so $u = |p|$ at the optimum: the objective is
split's $\varepsilon_e (p^{\text{in}} + p^{\text{out}})$ without
simultaneity.  Charging $x$ MW only to spill it withdraws
$\Delta_b x$ from the bus, earns $-\pi_b \Delta_b x$ and costs
$\varepsilon_e \Delta_b x$, so a spill pays only where

```math
\pi_b \;<\; -\,\varepsilon_e
```

independent of $\eta^{\text{in}}, \eta^{\text{out}}$ (the spilled
energy is lost whole; compare split's
$-\varepsilon_e (1+\eta_{rt})/(1-\eta_{rt})$).  With every bus price
$\ge -\varepsilon_e$ the relaxation is exact up to degenerate ties at
equality.  The cost: $+1$ column and $+2$ rows per battery and block.
With $\varepsilon_e = 0$ (default) nothing is built and the LP is the
plain single-flow model, row for row.  Output:
`Battery/throughput_sol` (only when built); PAMPL
`battery("<bat>").throughput`.

**Post-solve spill check (`battery_spill_check`, default `warn` when
`single`).**  For every battery block,

```math
s_b \;=\; \bigl(a_b\, e_{b-1} - \Delta_b\,\varphi(p_b) - \Delta_b\,\text{offtake}_b\bigr) - e_b \;\ge 0
```

is the slack of the tighter SoC row, evaluated in $O(1)$ per block from
the solution vector (no extra solve).  Blocks with
$s_b > $ `battery_spill_tol` $\cdot \max(\overline{E}_b, 1)$ (default
$10^{-6}$) are counted; the log gives per battery the count, the total
MWh spilled and the three worst blocks with their bus LMP, and
`Battery/spill_sol` (MWh) lists the flagged blocks.  `error` also fails
the run; `off` skips the check.  Remedies: `cost_eps` above the
magnitude of the most negative bus price, or `flow_mode = split`.
Spills at a zero bus price ($|\lambda_b| \le 10^{-6}$ \$/MWh) are
counted apart and only logged at info level: the surplus is free there,
so charging and spilling costs the same as charging less, which the
split model can do; they are alternative optima, not a relaxation gap,
and do not fail an `error` run.  They are frequent in systems with
curtailed solar (on a large real-system case with curtailed solar,
every spill of its single-flow batteries was at $\lambda_b = 0$).  For MIP
models the multi-period valid inequalities of Morales
[[53]](#ref53) are future work.

#### Energy Bounds

`emax` / `emin` are per-(stage, block) schedules, clipped by the
installed energy capacity $\bar{C}^{E}_{e,t}$ (`capacity`):

```math
\underline{E}_{e,t,b} = \max(0,\ \texttt{emin}_{t,b})
\;\leq\; e_{e,s,t,b} \;\leq\;
\overline{E}_{e,t,b} = \min(\bar{C}^{E}_{e,t},\ \texttt{emax}_{t,b})
\qquad \forall \; e, s, t, b
```

A dated `emax` schedule (maintenance, staged commissioning) therefore
changes the bound block by block.  For an expandable storage the energy
column is also bounded by the capacity column,
$e_{e,s,t,b} \le \bar{C}^{E}_{e,t}$ (§5.11).
<!-- source: include/gtopt/storage_lp.hpp (block_maxmin_at), include/gtopt/system_context.hpp -->

#### Daily Cycle Limit (`max_cycles_day`)

With `max_cycles_day` $N_e > 0$ and a finite stage capacity
$\bar{C}^{E}_{e,t}$, one hard row per 24 h window
$\mathcal{B}^{(k)}_t$ caps the cell-side discharge throughput:

```math
\sum_{b \in \mathcal{B}^{(k)}_t} \frac{\Delta_b}{\eta^{\text{out}}_{e,t,b}}\,
p^{\text{out}}_{e,s,t,b} \;\leq\; N_e\, \bar{C}^{E}_{e,t}
\qquad \forall\; e, s, t, k \qquad \text{(C69)}
```

The coefficient is the discharge drain of the SoC balance, so one full
discharge of the usable capacity is one cycle and the losses count.
Chronological stages use consecutive 24 h windows; a `daily_cycle`
stage (one rescaled day) has a single window.  With `period_hours` the
windows are real days and the right-hand side is rescaled by the
stage's repetition factor.  It is a constraint, not a cost: it never
enters the objective.  A battery under `battery_flow_mode = single`
does not build it.
<!-- source: include/gtopt/storage_lp.hpp (CycleLimitName), source/battery_lp.cpp -->

#### Initial and Final Conditions

For the **first block** of the first stage:

```math
e_{e,s,t_0,b_0} \in [\underline{E}_e^{\text{ini}},\; \overline{E}_e^{\text{ini}}]
```

where $E_e^{\text{ini}}$ defaults to the stage bounds if not specified.

For the **last block** of the horizon a final SoC target is enforced
only when `efin` is set (otherwise the energy bound $\underline{E}$ is
the only floor).  `emin` is the **physical floor** (vmin: e.g. the
intake level of a reservoir's turbines) and `efin` the
**end-of-horizon target**; $`E^{\text{fin}} \ge \underline{E}_{T,b_{\text{last}}}`$
is an input invariant, and a lower `efin` is treated as the floor
(`validate_planning` warns):

```math
e_{e,s,T,b_{\text{last}}} \;\geq\; \max\bigl(E_e^{\text{fin}},\;
\underline{E}_{T,b_{\text{last}}}\bigr)
```

On a storage whose `efin_mode` resolves to soft (Reservoir, Battery,
LNG terminal, …: `efin_cost > 0`, or `efin_mode: "soft"` with any
`efin_cost >= 0`, 0 being a free slack; a bare `efin_cost: 0` is an
input error, internal #1104) the row is soft:
$e + s^{\text{fin}} \ge E^{\text{fin}}$, priced at
`efin_cost`, with the slack bounded by the hard terminal floor

```math
0 \;\le\; s^{\text{fin}} \;\le\;
\max\!\bigl(0,\; E^{\text{fin}} - \underline{E}_{T,b_{\text{last}}}\bigr)
```

where $`\underline{E}_{T,b_{\text{last}}}`$ is the `emin` of the last
block (capped by the emin ramp).  The soft target relaxes down to the
floor, never below it,

```math
e \;\ge\; E^{\text{fin}} - s^{\text{fin}} \;\ge\; \underline{E}_{T,b_{\text{last}}}
```

also under `strict_storage_emin = false`, where the energy column
carries no floor.  An `efin` at the floor gets a zero slack bound: the
target may be missed, the physical floor never.
`free_level` storages (no floor) keep the slack unbounded.

#### Inter-Stage Linking

The final SoC of stage $t$ links to the initial SoC of stage $t+1$:

$$
e_{e,s,t+1,b_0} = e_{e,s,t,b_{\text{last}}}
$$

#### Commissioning After the First Stage

A state-carrying storage (any class with `use_state_variable` on and no
daily cycle) that is inactive in stage $t-1$ and active in stage $t$ has
no previous SoC to inherit, within one LP or across an SDDP phase
boundary.  Its initial-state column is then **fixed** and no state link is
queued:

$$
e^{\text{ini}}_{e,s,t} = E_e^{\text{ini}}
$$

Before this rule the column was free in
$[\underline{E}_e, \overline{E}_e]$ (same LP) or an unlinked SDDP `sini`,
so the model could start the new unit with free stored energy.  Only a
**battery** may omit `eini` here: it then starts at $\underline{E}_e$ and
`validate_planning` emits one warning.  For reservoirs, LNG terminals,
thermal / hydrogen / ammonia storage, volume rights and allowance pools a
missing `eini` at commissioning is a validation error.  The global first
stage keeps the rule above (free in the stage bounds when `eini` is
unset).  Storage without a state variable closes every stage with
$e^{\text{fin}} = e^{\text{ini}}$ and keeps its free start.

#### Start Level of an Expandable Storage (`eini_capacity`)

An expandable storage (energy-axis `capainst` column $\bar{E}\_{e,t}$)
bounds its start level by the installed energy capacity, like every
energy level of the stage:

```math
e^{\text{ini}}_{e,s,t} \;\le\; \bar{E}_{e,t}
```

The row is written for every start-level column created in the stage:
the global first stage, a commissioning stage, a chained cycle-group or
free periodic start, a reset stage (`break_stage_chain`) and an unlinked
SDDP `sini`.  A same-phase stage reuses the previous stage's end level,
already bounded by its own capacity row; an SDDP-linked `sini` is the
previous phase's end level, bounded there.  The column bounds only know
the capacity column's upper bound (`capmax`): without the row a free
start level (`eini` unset, a state variable) started full with nothing
built and discharged that energy for free (#1153).  A pinned
`eini` above the built size forces the build, or is infeasible when the
expansion cannot reach it.

#### Daily Cycle on Representative Days (`daily_cycle`)

A representative-day stage $t$ has 24 hour-of-day blocks whose durations
$\Delta_b$ add up to $`D_t = 24\,n_t`$ hours ($n_t$ = days represented).
With `daily_cycle` (the battery default) the balance above is written for
ONE day: every $\Delta_b$ in the SoC balance is multiplied by
$\kappa_t = 24 / D_t$, while the objective still weighs the flows with the
full $\Delta_b$.  Each stage is closed,

$$
e_{e,s,t,b_{\text{last}}} = e_{e,s,t}^{\text{ini}}
\qquad (\Delta e_{e,s,t} = 0),
$$

so no energy moves between days, and the energy bounds apply to the
single simulated day.  Stage-to-stage coupling and SDDP state variables
are off for such storages.

#### Per-Stage Form of the Close (`cycle_close`)

<!-- source: include/gtopt/storage_lp.hpp, include/gtopt/cycle_close.hpp -->

The close of a storage without a state variable (`daily_cycle`, or
`use_state_variable = false`; Battery and Reservoir) takes one of three
forms per stage, selected by `cycle_close` (one name, or one per active
stage; LP row `storage_close`):

| `cycle_close` | Row |
|---------------|-----|
| `equal` (default) | $e_{e,s,t,b_{\text{last}}} = e_{e,s,t}^{\text{ini}}$ |
| `le` | $e_{e,s,t,b_{\text{last}}} \le e_{e,s,t}^{\text{ini}}$ |
| `none` | no row; the level carries to the next stage |

With `none` on stage $t$, the start level of stage $t+1$ is
$e_{e,s,t,b_{\text{last}}}$ (same phase: the same column; next phase: a
state-variable link, as with `use_state_variable`), so a run of `none`
stages followed by an `equal` stage closes one multi-stage cycle (e.g. a
week of daily stages with a free end, then daily cycles).  `none` on the
last stage of the horizon leaves the end level free.

`le` lets the stored energy only decay or be discharged over the stage.
A battery that starts at $`E_e^{\text{ini}} > 0`$, has a standing loss
$`\lambda_e > 0`$ and cannot charge in stage $`t`$
($`\overline{P}^{\text{ch}}_{e,t,b} = 0`$ for every block) has
$`e_{e,s,t,b_{\text{last}}} < e_{e,s,t}^{\text{ini}}`$ whatever it does, so
the `equal` close is infeasible there.  The same holds for a **full
start**: when the battery cannot charge in the trailing blocks
$`R = \lbrace b_{\text{last}}-m+1, \dots, b_{\text{last}} \rbrace`$ of the
stage, ending at $`E_e^{\text{ini}}`$ needs the level
$`E_e^{\text{ini}} / \prod_{b \in R} (1 - \lambda_e \Delta_b \kappa_t)`$
before them, which must not exceed the $`\overline{E}_e`$ of the block
before $`R`$.  The charge capability of a block is
$`\min(\overline{P}^{\text{ch}}_{e,t,b}, \overline{P}_{g,t,b})`$ over the
co-located charge sources $`g`$ (`source_generator`, `charge_source`, and the
`<battery>_charge_source` user constraints `plp2gtopt` / `plexos2gtopt`
emit; any other user constraint is not recognised).  With
`model_options.auto_relax_unchargeable_close` (default off) such a stage
uses `le` when the battery gives no explicit `cycle_close` for it and its
start level is bounded by $`E_e^{\text{ini}}`$ (the first-stage chain of
the horizon; a free start level, such as a later SDDP phase without a
state variable, would let `le` create energy).  The load-time bound
check (`sanity_options.bound_check`) reports the unrelaxed case before
the LP is built: an error under `strict`, a warning under `warn`.

#### Cyclic Window Inside a Stage (`cycle_window`)

<!-- source: include/gtopt/storage_lp.hpp (StorageOptions::cycle_window_hours) -->

A closing storage (no state variable) with `cycle_window` $`W > 0`$ h
(Battery and Reservoir; LP row `cycle_window`) also returns to its start
level at every window boundary strictly inside the stage: for each block
$`b`$ whose cumulative end time $`\sum_{b' \le b} \Delta_{b'}`$ is a
multiple of $`W`$ and $`b \ne b_{\text{last}}`$,

```math
e_{e,s,t,b} = e_{e,s,t}^{\text{ini}}
\qquad(\le\ \text{with the le close})
```

With hourly blocks and $`W = 24`$ this is one cycle per day inside a
chronological week.  The rows are not written on a PLP-compressed
`daily_cycle` stage (its blocks already stand for one day), nor under
`cycle_close = none`.

#### Weighted Cycle Groups (`Stage.cycle_group`)

Consecutive stages of one phase sharing a `cycle_group` id $G$ form one
storage cycle for every `daily_cycle` storage.  Stage $d \in G$ (in
stage order) stands for $w_d$ identical repetitions of its day
(`Stage.cycle_weight`, default $D_d/24$; e.g. a weekday and a weekend day
of a typical week, $w = 5$ and $w = 2$).  With
$\Delta e_d = e_{d,b_{\text{last}}} - e_d^{\text{ini}}$ the SoC change of
one repetition, the per-stage closure is replaced by

```math
\begin{aligned}
e_{d+1}^{\text{ini}} &= e_d^{\text{ini}} + w_d\,\Delta e_d
  && \text{(chain, } d, d{+}1 \in G\text{)} \\
e_{d_{\text{first}}}^{\text{ini}} &= e_{d_{\text{last}}}^{\text{ini}}
  {}+ w_{d_{\text{last}}}\,\Delta e_{d_{\text{last}}}
  \;\Longleftrightarrow\; \sum_{d \in G} w_d\,\Delta e_d = 0
  && \text{(closure)} \\
\underline{E} \le\; &e_{d,b} + (w_d - 1)\,\Delta e_d \;\le \overline{E}
  && \forall b,\; w_d > 1 \text{ (last repetition)}
\end{aligned}
```

The SoC in repetition $j$ is $`e_{d,b} + j\,\Delta e_d`$, linear in $j$, so
bounding the first repetition (the column bounds) and the last one bounds
every repetition exactly: the group is a feasible chronological cycle of
$w_d$ copies of each day in stage order (for integer weights), with no
energy created or lost beyond the modelled efficiencies.  Self-discharge
is applied per simulated day only (the carried level is not decayed
across repetitions).  When the objective weights of the stages are
proportional to $w_d$ (e.g. $w_d$ = days per typical week, $n_d$ = days
in the month), the closure is equivalent to
$`\sum_d n_d\,\Delta e_d = 0`$ over the month.  For an expandable storage
the last-repetition upper bound is also written against the installed
capacity column.  The next stage after a group starts from the group's
start level.  A group never crosses a phase boundary (validation error),
so no SDDP state is needed.  This is the intra-/inter-period decomposition
of Kotzur et al. (2018) with the period order fixed inside the group, and
it reduces to the daily closure when every $\Delta e_d = 0$.

#### Typical Periods with Weighted Blocks (`Stage.period_hours`)

A stage may sample a chronological period of `period_hours` $= H_t$ real
hours (a typical week, $H_t = 168$, or a day) and stand for several of
them.  Its block durations $d_b$ are then WEIGHTS: they enter the
objective, energy budgets, flows into coupled reservoirs and every
`dur[b]` of a user constraint, and add up to the represented time
$`D_t = H_t\,n_t`$.  The real time step is

```math
\Delta_b = d_b\,\kappa_t, \qquad \kappa_t = H_t / D_t .
```

A `daily_cycle` storage uses $\kappa_t$ instead of $24/D_t$: its balance
runs on the real steps and the per-stage closure closes the period (a
weekly cycle for $H_t = 168$; cycle groups chain periods the same way).
Its `max_cycles_day` cap is written per real 24 h window.  Ramp limits,
minimum up / down times and start windows use $\Delta_b$; costs and
reported prices keep the weighted $d_b$, so duals stay in $/MWh.
Non-uniform real steps (1 h / 2 h mixes, Chebyshev quadrature weights)
are supported throughout; a stage without `period_hours` is unchanged.

#### Periodic Stages: what wraps and what is a state (`Stage.periodic`)

A stage is PERIODIC (a circular typical day / week) when `Stage.periodic`
is true; unset, it is periodic when `period_hours` is set or
`sampling = "point"`.  It stands for $n_t = D_t / H_t$ repetitions of its
period (real, not necessarily integer; 1 without `period_hours`).  Each
intra-period coupling wraps around the period (block $N-1 \to$ block 0)
only where an option asks for it, so a case that sets none of them keeps
the chronological / legacy rules:

| Coupling | Option | Periodic stage, option on | Option off (default) |
|---|---|---|---|
| Commitment $u/v/w$, min up / down, start tiers, ramps | `Commitment.cycle = "stage"` | wrap, no `initial_*`, start / stop costs $`\times\,n_t`$ | chronological from `initial_status` |
| LineCommitment C1, min up / down, start tiers | `LineCommitment.cycle = "stage"` | wrap, no `initial_status` pin, costs $`\times\,n_t`$ | chronological from `initial_status` |
| User constraint `<attr>_prev` at block 0 | `model_options.prev_stage_link = "period"` | last block of the same stage | previous stage's last block (same phase), else `initial_<attr>` at the horizon start; first stage of a later phase: row not emitted at that block; otherwise 0 |
| `daily_cycle` storage (cyclic) | `model_options.periodic_storage` | closes within the period; free start level per stage, `eini` / `efin` not applied | closes per stage; start chained to the previous stage, `eini` pins the first |
| State storage | `model_options.periodic_storage` | NOT periodic: one-cycle balance, $`e^{\text{fin}} = s + n_t\,\Delta`$ | weighted blocks as one stretched sequence |

**Cyclic or state is the user's choice per element.**  Every storage
element (Battery, Reservoir, LngTerminal, Hydrogen / Ammonia / Thermal
storage, AllowancePool, VolumeRight) is either *cyclic*
(`daily_cycle = true`: the level closes within each stage / typical
period and is not an SDDP state — short-duration storage, a 2–4 h
battery, a small daily-regulation pond) or a *state storage*
(`daily_cycle = false`, `use_state_variable = true`: the level is carried
to the next stage / phase — reservoirs, LNG tanks, pumped hydro, large
BESS).  Defaults: `daily_cycle` is true for a Battery and false for every
other storage, so a long-duration battery needs both
`"daily_cycle": false` and `"use_state_variable": true`.

**State storage on a periodic stage** (`periodic_storage = true`,
`period_hours` set, $n_t \ne 1$).  With $s = e^{\text{ini}}_t$ the stage
start level (previous stage end, `sini` across phases), the balance runs
on ONE cycle with real steps $`\Delta_b = d_b\,\kappa_t`$:

```math
x_{t,b} = x_{t,b-1}\,(1 - \ell\,\Delta_b) + \Delta_b\,\bigl(\eta_{in}\,f^{in}_b
  - f^{out}_b/\eta_{out} - q^{drain}_b\bigr), \qquad x_{t,b_0 - 1} = s,
```

and the stage end is the level after $n_t$ cycles (row `cycle_scale`):

```math
e^{\text{fin}}_t = s + n_t\,(x_{t,b_{last}} - s) .
```

The level of repetition $j$ is $`x_{t,b} + j\,(x_{t,b_{last}} - s)`$,
linear in $j$, so bounding the first repetition (column bounds) and the
last one, $`m_t = \lceil n_t \rceil`$ (rows `cycle_shift`;
`reservoir_periodic_bounds = "first_last"` for a reservoir, always for the
other storages),

```math
\underline{E}_b \le x_{t,b} + (m_t - 1)\,(x_{t,b_{last}} - s)
  \le \overline{E}_b \quad \forall b,
\qquad \underline{E} \le e^{\text{fin}}_t \le \overline{E},
```

bounds every repetition (conservatively for a fractional $n_t$).

With `reservoir_periodic_bounds = "last"` a reservoir keeps only the
`cycle_shift` rows and the limits of $`e^{\text{fin}}_t`$; the one-cycle
levels $`x_{t,b}`$ (the first repetition) are free.  The limited
repetition is the one that ends at $`e^{\text{fin}}_t`$: the rows use
$n_t - 1$ in place of $m_t - 1$, so the level of its last block is
$`e^{\text{fin}}_t`$ also for a fractional $n_t$.  When $s = \overline{E}$
the first repetition can hold its limits only through a release that all
$n_t$ repetitions copy, so one more unit at the start costs about $n_t$
units and the water value turns negative.  Without those bounds the first
repetition leaves the range by at most its own swing,
$`\max_b (x_{t,b} - s)`$.  When $m_t = 1$ the column bounds stay.  The
overflow spill law then reads the level of that last repetition in place
of $`x_{t,b}`$.

With `reservoir_periodic_bounds = "none"` the `cycle_shift` rows are not
written either: only $`s`$ and $`e^{\text{fin}}_t`$ keep their limits, as
when the blocks of the stage are not chronological.  The overflow spill
law then reads $`e^{\text{fin}}_t`$ in every block, without its inflow cap.

The default is `"last"`.  `Reservoir.periodic_bounds` sets the form per
reservoir and per stage: on a week of typical days the first and the last
day are a large part of the stage and `"first_last"` fits, and a very large
reservoir, whose level moves little inside a day, can use `"none"`.
`plp2gtopt` writes these values.

A `VolumeRight` is an account of the stage volume, not a store with a
typical day: `periodic_storage` keeps its balance over the whole stage.
On one cycle a balance near zero would limit the use of the first
repetition, which all $n_t$ copy, so one more unit at the start would be
worth $n_t$ units, and $n_t$ times more at each earlier stage.

The
stage-end column $`e^{\text{fin}}_t`$ — not $`x_{t,b_{last}}`$ — is the next
stage's start, the SDDP state variable, the `efin` output, the target of
the global `efin` row and the anchor of seepage / discharge-limit rows;
`energy` reports the one-cycle levels.  Every flow into the balance
carries $\Delta_b$, including terms written by other elements
(VolumeRight extractions, LNG fuel burn, AllowancePool emission drawdown
and auction purchases), so stage totals are $n_t$ times the cycle:
inflows, deliveries, losses (self-discharge, boil-off) all scale by
$n_t$.  Energy-balance duals are reported per stored unit (scaled by
$\kappa_t$, as for `daily_cycle`).  With banded integration on point
stages the node weights use the same real steps.

**Cyclic storage on a periodic stage** (`periodic_storage = true`).  A
`daily_cycle` storage closes within the period and starts every periodic
stage from a fresh free level (no chain to the previous stage; `eini` /
`efin` are not applied, `validate_planning` warns); inside a weighted
cycle group the group chain still applies.

**Cyclic reservoir with an initial volume.**  A `daily_cycle` reservoir with
`eini` (and `cycle_close = equal`) starts and ends every stage $t$ at the same
volume, with or without `periodic_storage`:

```math
e^{\text{ini}}_{r,s,t} = e_{r,s,t,b_{\text{last}}}
  = \min\bigl(\max(e^{0}_r, \underline{E}_{r,t}), \overline{E}_{r,t}\bigr)
```

It is not a state: no stage depends on its volume, and a boundary cut that
prices it is read without that coefficient.  Without `eini` the level of each
stage is free.

With two typical days (a `cycle_group` of a work-day and a Sunday stage) the
group closes as a whole, not each day: it starts at $e^{0}_r$ and
$`\sum_d w_d\,\Delta e_d = 0`$ brings it back there, so the water turbined and
spilled over the repeated days equals their whole inflow.  A Sunday may store
water for the work days, within the volume limits of the first and the last
repetition of each day.

#### Point-Sampled Stages (`Stage.sampling = "point"`)

The typical-week samplers that produce these stages (uniform, peak /
ramp, Chebyshev–Gauss / –Lobatto with Fejér / Clenshaw–Curtis weights,
Wednesday-noon window) and an FY28 comparison are described in
[Typical-Week Sampling](../methods/typical-week-sampling.md).

In a block stage (default) a block value holds constant over the block,
whose length is the real step $\Delta_b$.  In a POINT stage the values are
samples AT the node times $t_k$ (`Block.time`).  For Chebyshev–Lobatto
nodes $t_0$ is the period start and $t_N$ the period end, and the
durations $w_k$ are quadrature weights (Clenshaw–Curtis), not intervals.
A periodic or chained period emits only $N$ blocks: node $N$ is the
same instant as node 0 of the next cycle, so it is dropped and node 0
carries $w_0 + w_N$ (the converters do this; `validate_planning` warns
when $t_{last} - t_0$ equals `period_hours`).
Integrals (costs, energy budgets, `dur[b]` of user constraints) keep
$`\sum_k w_k\,x_k`$, the exact quadrature of the node polynomial.  What
changes:

- Storage balances integrate between the nodes with the element's
  resolved `storage_integration` (below; defaults `lg4_pos` for
  reservoirs, `block` for batteries and the other storages).  With a
  banded rule the level $e_k$ is the state at $t_k$; closure and stage
  chaining use the level at the period end.
- Ramps default to `backward`, the interval slope (C4/C5 below with
  $h_k = t_k - t_{k-1}$); on a cyclic stage the first node wraps,
  $h_0 = t_0 + H - t_{N-1}$.  `central2` is opt-in and not recommended.
- Duration logic uses the cell partition $[\tau_{k-1}, \tau_k]$,
  $\tau_k = \sum_{j\le k} w_j$, of every stage (blocks on block stages,
  quadrature cells holding $t_k$ on point stages, validated).
  `max_cycles_day` days, `dur[b]` sums and block-stage commitment
  periods count cell durations: cell $k$ joins group
  $\lfloor (\tau_{k-1} + w_k/2)/P \rfloor$, so a nominal boundary snaps
  to the nearer cell end.
- **Commitment on point stages never lives on the nodes.**  Every unit
  has its own uniform grid of $P_g$ = max(`commitment_period`, 1 h)
  cells (default 1 h) aligned to the stage start (for the converters'
  typical week: Wednesday 12:00).  Node $k$ inherits the status of cell
  $c_g(k) = \min(\lfloor t_k / P_g \rfloor, C_g - 1)$,
  $C_g = \lceil H / P_g \rceil$: a node exactly on a cell boundary belongs to
  the
  LATER cell, the end node $t_N = H$ to the last one.
  $p_k \ge \underline P u_{c(k)}$, $p_k \le \overline P u_{c(k)}$; start-up /
  shut-down $v, w$ exist only at cell boundaries, and a ramp row gets the
  SU·$v$ / SD·$w$ allowance only when its stencil crosses into a new cell
  (inside a cell the plain ramp limit $`R\,h\,u`$ holds) under the default
  `ramp_allowance = "boundary"`, which the converters also write on
  point stages.  `"period"` gives every row of the period the allowance
  of its $v$ / $w$.  Min up / down
  and start windows count the cells' real hours.  Cells that hold no
  node carry no status of their own: the previous cell's status
  continues over them (so the binary count is the number of cells with a
  node, $H / P_g$ when the node spacing is below $P_g$).
- **Daily commitment grid** (`commitment_breaks`, opt-in; unit >
  `commitment_period` > `Stage.commitment_breaks` >
  `model_options.commitment_breaks`).  Given daily boundaries
  $b_1 < \dots < b_m$ in $[0, 24)$ h and the stage's clock start $s$
  (`Stage.start_hour`), the stage-time boundaries are
  $\tau_1 < \dots < \tau_K$, every $\tau \in (0, H)$ with
  $(s + \tau) \bmod 24 \in \lbrace b_i \rbrace$; the cells are
  $[0, \tau_1), [\tau_1, \tau_2), \dots, [\tau_K, H]$ (non-uniform,
  wrapping around midnight).  Node $k$ (point stages: $t_k$; block
  stages: the block midpoint) joins cell
  $c(k) = \lvert \lbrace j : \tau_j \le t_k \rbrace \rvert$ (half-open: a node on a boundary
  belongs to the later cell).  Everything else is the uniform grid's
  rule: one $u$ per cell holding a node, $v, w$ only at cell
  boundaries, empty cells continue the previous status, min up / down
  and start windows count the real cell hours, the boundary ramp
  allowance applies at cell boundaries.  On a cyclic stage whose length
  is a whole number of days and that does not start on a break, the
  first and last cells are two pieces of one daily cell: when both hold
  a node, $v_1 = w_1 = 0$, so the wrap row gives $u_1 = u_P$ (one status
  for the straddling cell).
- On block stages, blocks may carry `Block.commitment_cell` labels
  (refined sun-window blocks point at the base block they split): units
  without a `commitment_period` then keep one status per labelled cell,
  so refinement adds continuous columns only.
- Only ramps, storage interpolation / envelope, reconstruction and time
  stamps use the node times (and the point-stage commitment cells above).
- Cyclic commitment (`Commitment.cycle = "stage"`, typical periods):
  $u_1 - u_P = v_1 - w_1$ replaces the initial-status row; min up /
  down and start-tier windows are taken modulo the $P$ periods; start-up
  / shut-down costs carry the stage weight $\sum_b d_b /$`period_hours`.
  Commitment periods on point stages are at least 1 h (`auto` too,
  unset = 1 h).
- Duals: $\pi_k = \lambda_k / w_k$ is the node LMP.  With node $N$
  dropped (periodic grids) node 0 already carries $w_0 + w_N$, so no
  end merge is needed.  Hourly prices are rebuilt CELL-CONSTANT by
  default: $\pi_k$ holds on $[\tau_{k-1}, \tau_k]$ and an hour's price
  is the overlap-weighted mean, so $`\int \pi\,g\,dt = \sum_k \lambda_k u_k`$
  for every cell-constant quantity and a nonnegative node
  price never gives a negative hourly price.  The coefficient-space
  adjoint is an option (`price_reconstruction = adjoint`).
  Quantities are rebuilt with the interpolant of the storage rule
  (cell-constant for `block`, piecewise linear for `trapezoid`); the
  node polynomial only for smooth inputs.  `block_time.csv` gives
  $t_k$.

#### Storage Integration on Node Grids (`storage_integration`, provisional)

On a point-sampled stage (Chebyshev–Lobatto points $t_k$ from
`Block.time`, block weights $w_k$ = Clenshaw–Curtis weights) each
storage uses its resolved rule: the element's `storage_integration`,
else `reservoir_storage_integration` / `battery_storage_integration`,
else the global `storage_integration`, else `lg4_pos` for reservoirs and
`block` for every other storage.  Block stages always use the block
recursion, also selectable as `block`:

```math
e_k = e_{k-1}(1 - \ell\,w_k) + w_k\,\phi_k ,
```

with $\phi_k$ the net storage flow
($`\rho\,\eta_{in}\,p^{in}_k - \rho\,p^{out}_k/\eta_{out} - \rho\,s_k`$).  Its
period total is the block-weight (CC) quadrature, exact for polynomial
flows of the node degree.  The level $e_k$ is the state at the block end
$\tau_k = \sum\_{j \le k} w_j$, to first order — inconsistent with point
samples.

`trapezoid`, `lg4` and `lg6` define $e_k$ as the state AT the node $t_k$
(the last one at the period end) instead:

```math
e_k = e_{k-1}(1 - \ell\,(t_k - t_{k-1})) + \sum_{j \in S_k} D_{kj}\,\phi_j .
```

Here $`D_{kj} = \int_{t_{k-1}}^{t_k} L_j(t)\,dt`$ for the Lagrange basis
$L_j$ on a stencil $S_k$ of 2, 4 or 6 nodes nearest to the interval.
`trapezoid` uses the interval's two end nodes; at the window ends the
stencil is shifted to keep its size.  The matrix is then balanced on
its sparsity pattern so that BOTH

$$
\sum_k D_{kj} = w_j \quad\text{(columns)},\qquad
\sum_j D_{kj} = t_k - t_{k-1} \quad\text{(rows)}
$$

hold: a constant flow integrates exactly over every interval and the
period total stays exactly the CC quadrature, so the closure, the
`efin` state and the SDDP coupling are unchanged.  Signed rules use the
minimum-norm additive correction ($\min \lVert\delta\rVert_2$, i.e.
$\delta_{kj} = \alpha_k + \beta_j$); the `_pos` rules clip negative
weights and use an alternating row / column scaling, which keeps every
$D_{kj} \ge 0$.

Before the correction, the rule is exact at every node for linear
(`trapezoid`) or cubic (`lg4`) flows.  `lg4` has about 8 % negative
weight mass on Lobatto grids, which lets the LP shift energy inside an
interval (a phantom shift) and invalidates the envelope bound.  Plain
`lg4` / `lg6` are therefore not recommended for LP; `lg4_pos` is the
high-order option.  Only the storage's own charge,
discharge and drain columns are banded.  External injections into the
balance row, such as allowance pools, keep the block weight.  The dense
alternative, the exact cumulative integral $S = V J V^{-1}$ of the
global node interpolant, is not implemented in the LP.

**Envelope rows.**  The levels are bounded only at the nodes.  A charge
at $t\_{k-1}$ and a discharge at $t_k$ would therefore cancel inside the
row of $[t\_{k-1}, t_k]$, letting the storage shift up to
$`\tfrac12 \Delta_k\, p^{max}`$ beyond $e^{max}$ per charge→discharge
switch.  Every banded rule adds two sparse rows per interval, bounding
the level of the interpolated flows by their charge-only and
discharge-only integrals, taken with the nonnegative part
$D^+\_{kj} = \max(D\_{kj}, 0)$ of the balance weights (a negative weight
must not loosen the bound):

```math
e_{k-1} + \sum_{j \in S_k} D^+_{kj}\,\rho\,\eta_{in}\,p^{in}_j
  \le e^{max}_k \;(\text{or the installed capacity}),
```

```math
e_{k-1} - \sum_{j \in S_k} D^+_{kj}\,\rho\,
  \bigl(p^{out}_j/\eta_{out} + s_j\bigr)
  \ge e^{min}_k .
```

Storages whose input and output share one signed column get no envelope.

#### Elements on the Storage Base

Every element that keeps a stock across blocks, stages or phases builds
it with this storage model (`StorageLP`, `include/gtopt/storage_lp.hpp`):
batteries, reservoirs, LNG terminals, volume rights, allowance pools,
carrier storages, the GasPipe line pack (§5.19) and the EmissionZone
cumulative emissions of a `cap_window` (§5.14 bis).  The base owns the
level columns, the balance row, the stage chain, the SDDP state
(`efin` → `sini`), `eini` / `efin` and the cyclic close.  Three
options let an element without the user-facing storage fields use it:
an `eini` / `efin` given by the element (`StorageOptions::eini`,
`efin`: GasPipe passes the line pack of the nodes' `p_init`,
EmissionZone 0 t), missing `emin` / `emax` / `ecost` / `soft_emin`
fields (empty schedules), and a signed stock without a floor
(`free_level`: every level column is free below).  Unset, the LP is
unchanged.
<!-- source: include/gtopt/storage_lp.hpp -->

### 5.8 Converter Constraints

A converter $v$ couples a battery $e$ to a generator $g$ (discharge path) and
a demand $d$ (charge path) via a conversion rate $\rho_v$:

#### Discharge Coupling (Battery → Generator)

```math
p_{g,s,t,b} = \rho_v \cdot p_{e,s,t,b}^{\text{out}}
\qquad \forall \; s, t, b
```

#### Charge Coupling (Demand → Battery)

```math
\ell_{d,s,t,b} = \rho_v \cdot p_{e,s,t,b}^{\text{in}}
\qquad \forall \; s, t, b
```

The same $\rho_v$ is in both rows, so it changes the unit of the battery
side and models no loss: with $\rho_v = 0.9$, 50 MWh from the grid store
55.6 MWh and return 50 MWh.  Round-trip losses are the battery's
`input_efficiency` / `output_efficiency` (§5.7).

#### Non-Effective Coupler (Fail-Closed Rule)

A *coupler* — Converter, Turbine (§5.10), Pump (§5.10 bis), GasTurbine
and electric compressor (§5.19) — is the only path through which its
partner turns one resource into another.  In a stage where the coupler
is not *effective* (the coupler is inactive, or a reference it needs is
inactive or has no column), its coupling row cannot be written, and the
partner's producing column $x$ is **closed** instead of being left free:

$$
x \le \min(\bar{x}, 0), \qquad x \ge \min(\underline{x}, 0)
$$

(a negative, i.e. consuming / reverse, lower bound is kept).  For the
converter: if the converter is inactive or the battery is not in
service, $p\_{g,s,t,b}$, $p^{\text{in}}\_{e,s,t,b}$ and
$p^{\text{out}}\_{e,s,t,b}$ are closed, and the charge demand keeps its
upper bound but loses its floor, $\ell_{d,s,t,b} \ge \min(\underline{\ell}, 0)$
(a `pmin_charge` floor would otherwise draw energy into nothing).
Without this rule each of those stages produced energy from nothing.

**Stranded elements.**  An element that is active but whose required
part is out of service in the stage builds nothing there, exactly as if
it were inactive: a generator, demand or capacitor on an inactive bus, a
line with an inactive end bus, a waterway with an inactive junction, a
flow on an inactive junction, a gas supply / demand / pipe / compressor
on an inactive gas node, a carrier converter / process with an inactive
node.  A user-constraint term on such an element is an implicit 0 (an
"inactive element" drop).  A carrier storage on an inactive node keeps
its state but its flows are pinned at 0; an inertia provision whose
zones are all inactive builds no provision column.  A state-carrying
reservoir must not be active while its junction is inactive
(`validate_planning`): its volume would restart unlinked.

The closing is a *backstop*: `validate_planning` rejects the inconsistent
inputs up front (class / uid / name and stage / phase in the message):
a coupler whose one-to-one partner has a different `active` schedule
(Turbine ↔ generator / flow, GasTurbine ↔ generator, Converter ↔
battery / discharge generator, Pump ↔ waterway / load demand), a coupler
active while a shared reference is inactive (Turbine junction / waterway,
GasTurbine gas node, electric compressor motor bus), two turbines on one
generator, and a `must_run` commitment whose unit's coupler is inactive.
<!-- source: include/gtopt/coupler_fail_closed.hpp -->

#### Converter Capacity

When the converter has a capacity limit:

```math
p_{g,s,t,b} + \ell_{d,s,t,b} \;\leq\; \bar{C}_{v,t}
\qquad \forall \; s, t, b
```

$\bar{C}\_{v,t}$ is the converter's installed power.  A converter marked
for expansion has, in a stage before its first expansion stage, no
`capainst` column: there $\bar{C}\_{v,t}$ is the existing
`power_capacity` (0 when unset), written as the same row with a
constant right-hand side, and with $\bar{C}\_{v,t} = 0$ as zero upper
bounds on both columns (no row).  The synthetic discharge generator and
charge demand are rated at the largest per-stage power bound
(`power_capmax`), so an unbuilt candidate otherwise charged and
discharged at full power before it was built.  For the converter
synthesised from a battery, `Battery.power_capacity` / `power_expcap` /
`power_expmod` / `power_capmax` / `power_annual_capcost` /
`power_annual_derating` make it an expandable power axis (§5.11, with its
own `capainst` / `capacost` SDDP state columns), while the battery's own
`capacity` / `expcap` / … expand the energy axis $\bar{E}\_{e,t}$.

#### Charge / Discharge Rate Floors (`pmin_charge`, `pmin_discharge`)

For a battery with floors $\underline{P}^{\text{in}}\_{e,t,b}$
(`pmin_charge`) and $\underline{P}^{\text{out}}\_{e,t,b}$
(`pmin_discharge`) and ratings $\overline{P}^{\text{in}}\_{e,t,b}$ /
$\overline{P}^{\text{out}}\_{e,t,b}$ (`pmax_charge` / `pmax_discharge`),
`Battery.commitment` selects between two regimes.

**Hard floors** (`commitment` unset, default) — the synthetic charge
demand and discharge generator columns carry the floors as bounds every
block:

$$
\underline{P}^{\text{in}}_{e,t,b} \le \ell_{d,s,t,b} \le \overline{P}^{\text{in}}_{e,t,b},
\qquad
\underline{P}^{\text{out}}_{e,t,b} \le p_{g,s,t,b} \le \overline{P}^{\text{out}}_{e,t,b}
$$

**Per-mode floors** (`commitment = true`) — one binary per mode and
block, $u^{\text{in}}\_{e,s,t,b}$ (converter `u_charge`) and
$u^{\text{out}}\_{e,s,t,b}$ (the status $u$ of the synthesised commitment
`uc_<bat>_gen`, §5.15/§5.16, whose `pmin` is
$\underline{P}^{\text{out}}$):

```math
\underline{P}^{\text{in}}_{e,t,b}\, u^{\text{in}}_{e,s,t,b}
\le \ell_{d,s,t,b} \le
\overline{P}^{\text{in}}_{e,t,b}\, u^{\text{in}}_{e,s,t,b},
\qquad
\underline{P}^{\text{out}}_{e,t,b}\, u^{\text{out}}_{e,s,t,b}
\le p_{g,s,t,b} \le
\overline{P}^{\text{out}}_{e,t,b}\, u^{\text{out}}_{e,s,t,b}
```

The two modes have separate binaries: a floor fires only while the
battery is in that mode (PLEXOS *Min Charge / Min Discharge Level*,
UC.jl minimum charge / discharge rate).  A single shared $u$ would force
both floors at once whenever the battery operates.

**Charge/discharge exclusivity constraint** (row
`charge_discharge_exclusive`, `Battery.exclusive_charge_discharge`,
default `true` when unset) — the battery is never in both modes in the
same block:

```math
u^{\text{in}}_{e,s,t,b} + u^{\text{out}}_{e,s,t,b} \;\le\; 1
\qquad \forall \; s, t, b
```

**Battery commitment is opt-in.**  The discharge commitment
`uc_<bat>_gen` (status $u^{\text{out}}$) exists only when the modeller
asks for battery commitment: `Battery.commitment = true` (binary), an
explicit charge-mode Commitment of the battery (the relaxed
$u^{\text{out}}$ then pairs with the charge status in the exclusivity
row above), or an explicit discharge-mode Commitment (which replaces it).
A plain battery has **no** commitment column and no `gen_upper` /
`gen_lower` rows: its discharge column is bounded by
$\underline{P}^{\text{out}} \le p \le \overline{P}^{\text{out}}$ only.
The legacy always-on form — an LP-relaxed, cost-free
$u^{\text{out}} \in [0, 1]$ with
$p \le \overline{P}^{\text{out}} u^{\text{out}}$ and the vacuous
$p \ge 0 \cdot u^{\text{out}}$ for every battery, mirroring PLEXOS's
*Units* flag — is reachable with
`model_options.battery_commitment_synthetic = true` (monolithic only;
ignored with a warning under `method = sddp` / `cascade`, where it only
added one column, two rows and three non-zeros per battery and block to
every phase LP).  Since $u^{\text{out}}$ is free in $[0, 1]$ at zero
cost there, $u^{\text{out}} = p/\overline{P}^{\text{out}}$ is always
feasible and the optimum is the same with or without it, except where
another element reads that status: a user constraint
`commitment("uc_<bat>_gen")`, the `commitment` inertia plane of an
InertiaProvision on `<bat>_gen`, or the priority cut of a ReserveMarket
in which `<bat>_gen` bids (without a status the battery's deliverable
offer is a constant).  A user constraint naming `uc_<bat>_gen` of a
battery without it fails with an error that names these options.

With `exclusive_charge_discharge = false` the row is omitted and
simultaneous partial operation is limited only by the power envelope
$\ell/\overline{P}^{\text{in}} + p/\overline{P}^{\text{out}} \le 1$.  The
option is ignored when `commitment` is unset (no mode binaries;
`validate_planning` warns if it is set to `true` there).  In a
continuous phase both binaries are LP-relaxed and the row is still
emitted on the relaxed $u$'s; the floors then no longer bind (any
$p \in [0, \overline{P}]$ is reachable with $u = p/\overline{P}$).

**Uniform per-mode commitment** — a battery-mode
Commitment (`battery` + `mode`, or `Battery.commitment = true` with
`model_options.battery_commitment_model = "commitment"`) makes the
charge binary the status of a regular Commitment $c$ on the charge
demand $d$ instead of the converter's `u_charge`, i.e.
$u^{\text{in}}\_{e,s,t,b} \equiv u\_{c,s,t,b}$ with

```math
\underline{P}_{c,t,b}\, u_{c,s,t,b}
\le \ell_{d,s,t,b} \le
\overline{P}^{\text{in}}_{e,t,b}\, u_{c,s,t,b}
```

(C2 of §5.15 on the load column; $\underline{P}\_c$ is the commitment
`pmin`, defaulting to `pmin_charge`).  Every Commitment row then applies
to the charge mode unchanged — logic, exclusion, ramps, minimum up /
down time, start costs, commitment periods — with the load $\ell$ in
place of the generation $p$, initial power 0, and without the
generator-only terms (heat-rate gating, reserve headroom, no-load fuel,
power-based rows).  The exclusivity row above is emitted on the two
Commitment statuses.  With the default `battery_commitment_model =
"converter"` the LP is the `u_charge` form above.  The same C2 rows gate
any dispatchable demand that carries a Commitment with `demand`.
<!-- source: source/system.cpp (expand_batteries), source/converter_lp.cpp, source/commitment_lp.cpp -->

#### Fixed Storage Duration (Optional)

When `Battery.energy_power_ratio` $= H_e$ [h] is set and both axes have an
installed-capacity column, energy and power are built together:

```math
\bar{E}_{e,t} \;=\; H_e \cdot \bar{C}_{v,t}
\qquad \forall \; t
```

(one row per stage: both capacity columns are stage-level, shared by
the scenarios of the scene).

Without it the two axes are optimised independently, each at its own
annualised cost.

### 5.9 Reserve Constraints

User guides: [Reserve market](../reserve-market.md) (offer books,
§5.9 bis) and [Unit commitment](../unit-commitment.md) (status gating).

#### Reserve Zone Requirements

For each reserve zone $z$, the total up-reserve provided must meet the
requirement:

```math
\sum_{p \in \mathcal{P}_z} \gamma_{p,t} \; r_{p,s,t,b}^{\text{up}} + q_{z,s,t,b}^{\text{up}} \;\geq\; \overline{R}_{z,t,b}^{\text{up}}
\qquad \forall \; z, s, t, b
```

```math
\sum_{p \in \mathcal{P}_z} \gamma_{p,t} \; r_{p,s,t,b}^{\text{dn}} + q_{z,s,t,b}^{\text{dn}} \;\geq\; \overline{R}_{z,t,b}^{\text{dn}}
\qquad \forall \; z, s, t, b
```

where:
- $\gamma_{p,t}$ is the provision factor at stage $t$ (typically 1.0)
- $q_z^{\text{up}}, q_z^{\text{dn}} \geq 0$ are reserve shortage
  (curtailment) variables
- $\overline{R}_{z,t,b}^{\text{up/dn}}$ is the reserve requirement (MW)

**Soft requirement and the objective constant.**  With a shortage cost
$c^{R}\_{z,t,b}$ (`urcost` / `drcost`, fallback
`model_options.reserve_shortage_cost`) the static requirement is built in
the equivalent *served-requirement* form: a column
$\rho\_{z,s,t,b} = \overline{R}\_{z,t,b} - q\_{z,s,t,b} \in [0, \overline{R}\_{z,t,b}]$
with objective coefficient $`-c^{R}\,\epsilon_{s,t,b}`$ ($\epsilon$ = the block
cost factor: probability × discount × duration) and the row
$`\sum_p \gamma_{p,t}\,r_{p,s,t,b} - \rho_{z,s,t,b} \geq 0`$.  Substituting
$\rho = \overline{R} - q$ gives the shortage form above plus the constant
$`+c^{R}\epsilon\,\overline{R}`$, which gtopt adds to the LP-external
objective constant (`LinearProblem::add_obj_constant`, the same mechanism as
the demand-fail baseline):

```math
c^{R}\epsilon\,\overline{R}_{z,t,b} \;-\; c^{R}\epsilon\,\rho_{z,s,t,b}
\;=\; c^{R}\epsilon\, q_{z,s,t,b}
```

so the reported objective (`get_obj_value()`, SDDP upper/lower bounds) is
the real operating cost: a met requirement contributes $0$, a short one
$`c^{R}\epsilon\,q`$.  The LP rows, columns, costs and bounds are untouched
(dispatch and duals are bit-identical to the form without the constant);
the constant rides on the solver's native objective offset, is scaled by
`scale_objective` like every column cost, and is reported per LP as
`objective.constant` in the LP-scales JSON.  The SDDP feasibility
(elastic) clone zeroes the constant; optimality cuts carry it as a
state-independent intercept, exactly like the demand-fail baseline.  The
plane-based (dynamic) requirement below has a *variable* requirement $R$
and prices only the explicit shortage column $s \geq 0$, so it has no
valuation term and needs no constant.  A hard requirement (no cost) moves
$\overline{R}$ to the row RHS and has no column at all.
<!-- source: source/reserve_zone_lp.cpp (add_requirement) -->

#### Provision Column Bounds

Each provision $p$ of generator $g$ has, per block, the column
$`r^{\text{up}}_{p,s,t,b} \in [\underline{R}^{\text{up}}_{p,t,b},\ \overline{R}^{\text{up}}_{p,t,b}]`$
(`urmin`, `urmax`; down alike), with $\overline{R}$ defaulting to the
generator column upper bound when `urmax` is unset.  Under a
maintenance outage (`outage_reserve_mode`) an explicit $\overline{R}$
is scaled by the available fraction (`proportional`) or zeroed
(`exclude`).  With a commitment the `urmin` floor is moved to the
u-gated row below.  For an expandable generator with
`ur_capacity_factor` $\kappa^{\text{cap}}_p$:

```math
r^{\text{up}}_{p,s,t,b} \;\le\; \kappa^{\text{cap}}_{p,t,b}\, \bar{C}_{g,t}
\qquad \forall\; p, s, t, b \qquad \text{(C70)}
```
<!-- source: source/reserve_provision_lp.cpp (add provision col, capacity row) -->

#### Reserve–Generator Coupling

Up-reserve provision is limited by the generator's headroom:

```math
p_{g,s,t,b} + r_{p,s,t,b}^{\text{up}} \;\leq\; \bar{C}_{g,t}
\qquad \forall \; p \in \mathcal{P},\; s, t, b
```

With a `Commitment` on the generator the up
row is gated by the status $u$: $`p + r^{\text{up}} \le \bar{P}\,u`$.
When the generator is expandable the headroom row has the capacity-column form
$p + r^{\text{up}} - \bar{C}_{g,t} \le 0$; it is kept and a separate
u-gated row $`p + \sum_p r_p^{\text{up}} - \bar{P}\,u \le 0`$ is added
($\bar{P}$ = generation column upper bound, the same big-M as the
`gen_upper` row), so a de-committed unit offers no reserve.
<!-- source: source/reserve_provision_lp.cpp
(gate_reserve_provisions_by_status) -->

A generator with a `GeneratorProfile` (or a generator-owned
`CapacityProfile`) can only hold up reserve from the resource it does not
use.  Its profile keeps the spillover column $s$
($`p + s = \pi_{t,b} \bar{C}_{g,t}`$, also without a spillover cost) and
each up provision adds

```math
r_{p,s,t,b}^{\text{up}} - s_{g,s,t,b} \;\leq\; 0
\qquad\text{(\texttt{uprofile})}
```

(shared-headroom provisions share one such row), so
$`p + r^{\text{up}} \le \pi \bar{C}`$: a PV plant at night offers no up
reserve.  The headroom rows above ignore the profile; before this row a
profiled unit sold its whole rating as up reserve.  The row follows the
profile under apertures, which move $s$'s row and bound.
<!-- source: source/reserve_provision_lp.cpp (add_up_profile_row),
source/generator_profile_lp.cpp -->

Down-reserve provision is limited by the generator's operating range:

```math
p_{g,s,t,b} - r_{p,s,t,b}^{\text{dn}} \;\geq\; \underline{P}_{g,t,b}
\qquad \forall \; p \in \mathcal{P},\; s, t, b
```

With a commitment the floor becomes the committed minimum gated by the
status: $`p - r^{\text{dn}} - \underline{P}^{c}_{g,t,b}\,u \ge 0`$, with
$\underline{P}^{c} = \max(\underline{P}_g, \texttt{Commitment.pmin})$ for a
`Commitment` (both formulations).  Offline (cold) up reserve
becomes $r^{\text{up}} \le \overline{R}^{\text{up}}(1-u)$ and the
`urmin` / `drmin` floors $`r - \underline{R}\,u \ge 0`$.

#### Output Range of a Reserve (opt-in)

A provision with `output_min` $`= \underline{O}`$ or `output_max`
$`= \overline{O}`$ [MW] is given only while the output of the generator is
in $[L, H]$, $L = \max(\underline{O}, \underline{P}_g)$,
$H = \min(\overline{O}, \overline{P}_g)$.  Per generator, block and
distinct range there is one selector $`z \in \{0,1\}`$ (`in_range`):

```math
\begin{aligned}
z &\le u && \text{(\texttt{range_status})} \\
p + \sum_{\mathcal{P}} r^{\text{up}} + (\overline{P}_g - H)\,z
  &\le \overline{P}_g\,u && \text{(\texttt{range_upper})} \\
p - \sum_{\mathcal{P}} r^{\text{dn}} - (L - \underline{P}_g)\,z
  &\ge \underline{P}_g\,u && \text{(\texttt{range_lower})} \\
r^{\text{up}} &\le \min(\overline{R}^{\text{up}}, H - L)\,z
  && \text{(\texttt{range_up_provision})} \\
r^{\text{dn}} &\le \min(\overline{R}^{\text{dn}}, H - L)\,z
  && \text{(\texttt{range_dn_provision})}
\end{aligned}
```

$\mathcal{P}$ holds the `shared_headroom` provisions with this range, or
one provision.  A row is written only for a side that is tighter than the
unit's own limit; with neither side tighter nothing is added.  Without a
status, and with the power-based commitment, the limits of the unit are
constants ($u = 1$ on the right-hand sides).  With a range the floors
become $`r - \underline{R}\,z \ge 0`$.  $z$ is binary on chronological
stages of a monolithic run with an integer commitment or none, and in
$[0, 1]$ elsewhere: the mean over a load block of hourly points that
satisfy the rows satisfies them too, so the continuous form is a valid
outer model and the value function stays convex.  See
[unit commitment §7](../unit-commitment.md#output-range-of-a-reserve-output_min-output_max).

#### Native BESS Reserve Deliverability (opt-in)

When a battery $e$ sets `reserve_sustain_hours` $= T_e \ge 0$, the two
generic rows above are **not** emitted for the provisions of its
synthetic discharge generator.  Instead the linking converter adds, per
block, with $\mathcal{P}\_e$ the provisions of that generator,
$p^{\text{out}}$/$p^{\text{in}}$ the discharge/charge columns,
$e\_{e,s,t,b}$ the end-of-block SoC and $\overline{P}$, $\underline{E}$,
$\overline{E}$ the hard column bounds:

```math
p_{e,s,t,b}^{\text{out}} - p_{e,s,t,b}^{\text{in}} +
\sum_{p \in \mathcal{P}_e} r_{p,s,t,b}^{\text{up}}
\;\leq\; \overline{P}_{e,t,b}^{\text{out}}
\qquad\text{(\texttt{reserve_up_headroom})}
```

```math
p_{e,s,t,b}^{\text{in}} - \kappa_e\, p_{e,s,t,b}^{\text{out}} +
\sum_{p \in \mathcal{P}_e} r_{p,s,t,b}^{\text{dn}}
\;\leq\; \overline{P}_{e,t,b}^{\text{in}}
\qquad\text{(\texttt{reserve_dn_headroom})}
```

and, when $T_e > 0$,

```math
e_{e,s,t,b} - \frac{T_e}{\eta_{e,t,b}^{\text{out}}}
\sum_{p \in \mathcal{P}_e} r_{p,s,t,b}^{\text{up}}
\;\geq\; \underline{E}_{e,t,b}
\qquad\text{(\texttt{reserve_up_energy})}
```

```math
e_{e,s,t,b} + T_e\,\eta_{e,t,b}^{\text{in}}
\sum_{p \in \mathcal{P}_e} r_{p,s,t,b}^{\text{dn}}
\;\leq\; \overline{E}_{e,t,b}
\qquad\text{(\texttt{reserve_dn_energy})}
```

$\kappa_e = 1$ when `reserve_discharge_credit` is true (full inverter
range: a discharging battery can also regulate down by cutting its
output), $\kappa_e = 0$ otherwise (default, charge-side headroom only).
The SoC rows act on the post-self-discharge SoC $e_{e,s,t,b}$ of §5.7.

**Price property.**  No reserve column appears in any bus balance
(§5.1), so a reserve price $\pi_z \ge 0$ reaches a bus price
$\lambda_n$ only through the battery's own dispatch columns.  With row
duals $\mu^{\text{uh}}, \mu^{\text{ue}} \ge 0$, the up rows contribute
$+\mu^{\text{uh}}$ to the reduced cost of $p^{\text{out}}$ and
$-\mu^{\text{uh}}$ to that of $p^{\text{in}}$ (and $\mu^{\text{ue}}$ raises
the value of stored energy): they penalise injection and reward
withdrawal, so they can only *raise* $\lambda_n$.  The default down
headroom ($\kappa_e = 0$) only penalises withdrawal and never rewards an
injection.  Hence, at a bus with a free-disposal resource (a curtailable
injection or a generator above its minimum), $\lambda_n \ge 0$ is
preserved; a negative price can arise only from a pre-existing
non-disposable injection, or — with $\kappa_e = 1$ or a binding
`reserve_dn_energy` row in a pocket without disposal — from a genuine
physical shortage of down capability.

By contrast, the CEN PLEXOS formulation (`BAT_*_CF_GEN_COMP`) adds an
auxiliary battery whose discharge $g^{\text{aux}}$ is pinned to
$`\alpha\, r^{\text{dn}}`$ and enters the bus balance.  With $r^{\text{dn}}$
and $g^{\text{aux}}$ basic, the KKT conditions give
$\lambda_n = (c^{\text{dn}} - \pi_z)/\alpha$: the bus price is the
down-reserve price, amplified by $1/\alpha$ and with negative sign, even
when the battery itself has spare headroom; and the auxiliary tank
creates (or, on the up side, destroys) $`\alpha\,r`$ MWh per hour.
See `test/source/test_bess_reserve_native.cpp`.

**Per-side response caps** (PLEXOS `Max Response` / `Max Charge
Response`).  When a provision of the battery sets `urmax_response`,
`urmax_charge_response` (or the `dr` analogues), every provision of
that direction is split $r_p = r_p^{\text{dis}} + r_p^{\text{chg}}$
(`reserve_{up,dn}_split`), each part bounded by its cap
($\le \overline{M}_p^{\text{dis}}$, $\le \overline{M}_p^{\text{chg}}$) and
by its own side's headroom:

$$
p^{\text{out}} + \sum_p r_p^{\text{up,dis}} \le \overline{P}^{\text{out}},
\quad
\sum_p r_p^{\text{up,chg}} \le p^{\text{in}},
\quad
\sum_p r_p^{\text{dn,dis}} \le p^{\text{out}},
\quad
p^{\text{in}} + \sum_p r_p^{\text{dn,chg}} \le \overline{P}^{\text{in}}
$$

(the down discharge side exists only with `reserve_discharge_credit`).
The split columns and rows belong to each provision (LP label
`ReserveProvision`, provision uid; output
`ReserveProvision/reserve_{up,dn}_{discharge,charge}_sol`), so a battery
with several capped services (CPF, CSF, CTF) keeps one pair per
provision while the side rows sum over all of them.  Summed, these imply
the aggregate headroom rows, which stay.  Test: a
40/40 MW BESS on a 60 MW up requirement covers 50 with a 10 MW
charge-side cap (shortage 10), and needs a 35 MW charge with a 25 MW
discharge-side cap.

**Minimum energy held for the reserve.**  With
`reserve_sustain_hours` $= T > 0$ the two rows above keep
$`e \ge \underline{E} + (T/\eta^{\text{out}})\sum r^{\text{up}}`$ and
$`e \le \overline{E} - T\,\eta^{\text{in}}\sum r^{\text{dn}}`$: the battery
stores what it needs to deliver the reserve for $T$ hours.  This is all
the energy side of a reserve in the default model: the reserve columns
appear in no SoC balance and in no bus balance.

**Expected deployment energy: a study option, off by default.**  The
coefficients below are unset unless the case gives them, and the
converters do not write them (`plexos2gtopt --bess-energy-usage off`).  A
deterministic programme has no deviation to correct, so there is no
deployment to charge to it.  GenX does the same: its operational reserves
bound the storage power and the available energy, and its state-of-charge
balance has no reserve term (`storage_all.jl`).  The CNE annex on the SSCC
cost methodology (*Anexo Informe regulatorio SSCC*, June 2025, p. 6),
which modelled activation factors by making storage deliver part of its
held reserve as energy, reports that this led to injections in the solar
block at zero marginal cost, an operation it says should be limited to
what is strictly necessary.

The coefficients (`reserve_energy_usage_up/down`
$= a^{\uparrow}, a^{\downarrow}$ [MWh/MW/h] on the Battery, overridden per
provision by `ReserveProvision.ur_energy_usage` / `dr_energy_usage`, so
$a$ is per provision: PLEXOS uses 0.3 for CSF and 0 for CPF/CTF) work as
follows.  The SoC balance (§5.7) gets
the same coefficient as $a$ MW of discharge per MW of up reserve and $a$
MW of charge per MW of down reserve:

```math
e_b = e_{b-1} + \eta^{\text{in}} \Delta_b\, (p^{\text{in}} +
a^{\downarrow} \textstyle\sum r^{\text{dn}}) - \frac{\Delta_b}{\eta^{\text{out}}}
(p^{\text{out}} + a^{\uparrow} \textstyle\sum r^{\text{up}})
```

This is the physical counterpart of the PLEXOS `CF_GEN_COMP` /
`CF_LOAD_COMP` AUX (which injects $`a\,r`$ into the bus balance): the
energy moves the battery's own SoC and nothing enters a bus balance, so
the price property above is kept.  Test: $a^{\uparrow} = 0.5$,
$\eta^{\text{out}} = 0.8$, $r^{\text{up}} = 60$ lowers an idle SoC from
100 to 62.5; $a^{\downarrow} = 0.5$, $\eta^{\text{in}} = 0.9$,
$r^{\text{dn}} = 40$ raises it to 118.

**CEN PCP BESS mapping** (2026-11-07, e.g. `BAT_ALFALFAL_VR2`):

| PLEXOS | Structure | gtopt |
|--------|-----------|-------|
| `UPStorageBound_B` | $-0.95E + r^{\uparrow} \le 0$ | `reserve_up_energy`, $T = 1$ |
| `DOWNStorageBound_B` | $E + 0.95 r^{\downarrow} \le 177$ | `reserve_dn_energy`, $T = 1$ |
| `B_CF_GEN_COMP` | $`-g^{\text{aux}} + 0.3\,r^{\text{CSF,LW}} = 0`$ (CPF/CTF coef 0) | not written; with `--bess-energy-usage file\|static` per provision `dr_energy_usage` (SoC term mirrored in the bus balance: down = withdrawal, up = injection) |
| `B_CF_LOAD_COMP` | $`-l^{\text{aux}} + 0.3\,r^{\text{CSF,RS}} = 0`$ | not written; with `file\|static` per provision `ur_energy_usage` |
| `B_AUX` battery | 99 999 MWh, ±1000 MW, η = 1 | dropped |
| Battery `Capacity` | 177 MWh, dated 6.6 (maintenance) | `Battery.emax` schedule |
| `B_CapacityUp/Down` | $`E \lessgtr 10\,000`$ | inactive (never binding) |
| `C*_BESS` `Max Response` / `Max Charge Response` | per reserve, CSV `*_MRU/MRD` | `ReserveProvision.{ur,dr}max_response`, `…_charge_response` |
| `C*_BESS` `Min Provision` + `CSF_*_MIN_B` | $r - 5u \ge 0$ | `urmin` / `drmin` |

#### Dynamic Requirement: Max of Planes (CEN CPF)

A zone can set `urreq_planes` / `drreq_planes` instead of the fixed
`urreq` / `drreq`.  The requirement is then a variable $R_{z,b}$ bounded
below by the maximum of $K$ affine planes: the CEN Chile primary-reserve
requirement (Minuta GM-DPRO Nº05-2026 [[20]](#ref20), Anexo B, eqs.
(B.2)–(B.4)).  For each direction and block,

```math
R_{z,b} \;\ge\; \alpha_{k,b} + \delta^{D}_{k,b}\, D_{z,b} +
 \delta^{I}_{k,b}\, I_{z,b} + \delta^{C}_{k,b}\, C_{z,b} +
 \delta^{F}_{k,b}\, F_{z,b}
\qquad \forall\, k = 1..K \qquad (\texttt{urplane}_k)
```

```math
R_{z,b} \;\ge\; \max\{0,\ \overline{R}_{z,b},\ \underline{R}_{z,b}\}
\qquad\text{(column lower bound: \texttt{urreq} / \texttt{urmin} floors)}
```

```math
\sum_{p \in \mathcal{P}_z} \gamma_{p}\,\phi_{p,z}\, r_{p,b} +
 q_{z,b} - R_{z,b} \;\ge\; 0,
\qquad q_{z,b} \ge 0 \text{ priced at } c^{\text{rfail}}_z
\qquad (\texttt{urequirement})
```

with the terms

| Symbol | Meaning | Kind | JSON |
|--------|---------|------|------|
| $D_{z,b}$ | system load, $\ell \sum_{d} \bar{\ell}_{d,b}$ or a given value | **parameter** | `demand_load_factor`, `demands`, `system_load` |
| $I_{z,b}$ | online inertia $\sum_g H_g S_g u_{g,b}$ [MWs] | variable (commitment) or parameter | `inertia_zone` (its provisions, §5.17), `inertia_term`, `system_inertia` |
| $C_{z,b}$ | contingency: $C \ge p_g\ \forall g \in \mathcal{G}^C$ (up), $C \ge \ell_d\ \forall d \in \mathcal{D}^C$ (down) | variable | `contingency_generators` / `contingency_demands` |
| $F_{z,b}$ | signed flow sum on a corridor (**couples dispatch**, see below) | variable | `flow_lines` |

The down direction is identical with `drreq_planes`, `drmin` and the
down contingency set.  Every plane coefficient is a per-(stage, block)
schedule, so a dated coefficient set (PLEXOS switched sets on 2024-01,
2025-01, 2025-04-16, 2026-02-11 and 2026-07) is one schedule per field.
The max over planes is exact in an LP: $R$ only appears in $R \ge \cdot$
rows and in the balance row, so the optimum sits on the largest plane.

**Why the load term must be exogenous.**  PLEXOS, and the minutas
since ISSCC 2022 [[21]](#ref21), write the load term as total
generation, $D = \sum_g p_g - \sum \text{charge}$
(`Generation_Calculation`), a *variable*.  Since $\delta^D_k < 0$, each
extra MWh served lowers the requirement by $|\delta^D_k|$ MW, and the
generation columns pick up a credit $`\sum_k |\delta^D_k|\,\mu_k`$, where
$\mu_k \ge 0$ are the duals of the binding plane rows.  A bus with
spare cheap energy then clears at

```math
\lambda_n \;=\; c_{\text{marg}} \;-\; \sum_k |\delta^{D}_k|\,\mu_k ,
```

which is negative whenever $c_{\text{marg}} \approx 0$ (curtailed
solar): the LP serves load only to shrink the reserve requirement.  In
PLEXOS PCP 2026-11-07 h14 the `Generation_Calculation` dual is
$-0.366193$ \$/MWh, exactly
$(10.75\cdot 12.114 + 20.64\cdot 9.421 + 4\cdot 10.378)/1000$ from the
three binding requirement duals (CPF+@5m, CPF+@10s plane XI, CPF−).

The requirement has to depend on the *forecast* load, which is how CEN
first defined it: Minuta GM Nº34-2020 (ISSCC 2021) [[22]](#ref22)
regressed on demand because "la demanda es un dato de entrada al
problema de optimización" (CPF+@10s planes $515.89 - 18.99 D - 4.06 I$
and $713.97 - 35.70 D - 5.77 I$, CPF+@5m $434.2 - 18.65 D$, in GW and
GVAs).  Minuta GM Nº35-2021 then switched to generation as a "variable
directa".  gtopt's default `load_term: "exogenous"` restores the 2021
criterion: $D_{z,b}$ moves to the right-hand side and no bus-balance
column enters a plane row, so a marginal MWh of demand changes neither
$R$ nor any reserve dual, and the LMP is the energy-only marginal cost.
The exogenous $D = \ell \sum_d \bar{\ell}_d$ uses `demand_load_factor`
$\ell$ = **1.05** by default: the CEN PCP generation / demand ratio is
1.025–1.032 historically and 1.044–1.052 on recent days, and the
default sits at the top of that range on purpose, over-sizing rather
than under-sizing the reserve.  The endogenous PLEXOS form keeps
$\ell = 1$ by default (`Generation_Calculation` has no factor).
The PLEXOS form is available as `load_term: "endogenous_generation"`
for reconciliation only (a free column
$`D = \ell\,(\sum_g p_g - \sum \text{charge})`$).  The contingency term $C$
can still raise the price at the largest unit's bus
($\lambda = c + \delta^C \mu$): that is a real N−1 security cost, not an
arbitrage, and since $\delta^C > 0$ it never pushes a price negative.

**The inertia term: commitment, exogenous or endogenous.**  The
inertia inside the CPF planes (not the InertiaZone minimum, §5.17, which
is always a commitment constraint) has three forms, chosen per zone by
`inertia_term`:

| `inertia_term` | $I_{z,b}$ | couples to |
|----------------|-----------|------------|
| `"commitment"` (default) | $`\sum_{c} I_c\, u_{c,b} + \sum_{c \in \mathcal{F}} I_c`$ | commitment status $u$ |
| `"exogenous"` | `system_inertia`$\_{b}$, else $\sum\_{c \in \mathcal{M}} I_c$ | nothing (data) |
| `"endogenous"` | $`\sum_p \mathrm{pf}_p\, r^H_{p,b}`$, $r^H\_{p,b} \le p\_{g(p),b}$ | dispatch $p$ |

$I_c = \mathrm{pf}\_c \cdot \min($`provision_max`$, p\_{\max})$
($= H_c S_c$ when pf defaults to $H S / P\_{\min}$) is the unit's inertia
when on, summed over
the InertiaProvisions of `inertia_zone`.  `"commitment"` is the CEN
definition (minuta Anexo B, (B.1): Inercia $`= \sum_c I_c\,u_c`$): $u_c$
is the unit's Commitment status; a unit with no
status column counts only when it is forced on ($\mathcal{F}$:
$p\_{\min} > 0$), never through its dispatch.  `"exogenous"` puts a
given schedule on the plane RHS; without `system_inertia` it uses the
conservative must-run sum ($\mathcal{M}$: units whose status is pinned
to 1 by `must_run` / `fixed_status`, or uncommitted units with
$p\_{\min} > 0$) and logs a warning.  Less inertia means a larger
requirement ($\delta^I \le 0$), so the fallback over-sizes the reserve.
`"commitment"` is the default: the must-run-only `"exogenous"`
fallback can overstate the requirement several times over, while the
commitment form tracks the online units without adding a
negative-price channel of its own under an integer commitment.
**Known risk**: with a RELAXED
Commitment ($0 \le u \le 1$, the PCP setting), $u$ is itself an LP
variable bounded only by $p\_{\min} u \le p \le p\_{\max} u$: a cheap unit
behind a congested line can raise $u$ to $p / p\_{\min}$ and collect
$I_c |\delta^I| \mu / p\_{\min}$ per MWh — larger than the endogenous
credit, since $I_c / p\_{\min} > \mathrm{pf}$.  In the 3-bus case of
`test_reserve_inertia_term_default.cpp` relaxed `"commitment"` gives
6 negative bus-hours (min $-7.05$ \$/MWh) against 0 for `"exogenous"`;
with integer commitment both give 0 (the duals come from the fixed-$u$
LP).  `validate_planning` reports that channel (`reserve_coupling`) and
names the remedy: `inertia_term: "exogenous"` with a `system_inertia`
schedule, or an integer Commitment.
`"endogenous"` is the PLEXOS-compatible dispatch-based stamp: the
coupling row $p - r^H \ge 0$ lets a zero-cost unit earn
$`\mathrm{pf}\,|\delta^I|\,\mu`$ per MWh, and a curtailed hydro or solar
bus then clears at $`\lambda = -\mathrm{pf}\,|\delta^I|\,\mu < 0`$ (test:
pf = 10, $\delta^I = -0.0123$, $\mu = 100$ gives $\lambda = -12.3$,
while `"commitment"` and `"exogenous"` keep $\lambda = 0$).  The LP
works in GWs / GW for the $I$ and endogenous $D$ columns (column scale
$10^3$) so the plane coefficients ($\sim 10^{-5}$ per MWs) and the
definition rows stay within a narrow range; outputs are in MWs / MW.

**The corridor-flow term couples dispatch too.**  A plane with
`flow_coef` $\ne 0$ makes the requirement a function of an endogenous
line flow, the same mechanism as the generation load term routed
through the network: the flow column's reduced cost picks up
$\delta^F \mu$, which opens a spread of $\delta^F\mu$ between the two
ends of the corridor.  With a must-take injection on the exporting
side, its price becomes $\lambda_S - \delta^F \mu$ and can be
negative.  Test (`North special CPF`, 200 MW must-take solar in the
north, 10 \$/MWh gas in the south, reserve at 30 \$/MW, plane
$3 + F$): $\lambda_N = -20$, $\lambda_S = 10$; with the same 203 MW as
an exogenous `alpha`, $\lambda_N = \lambda_S = 0$.  The term is kept
for PLEXOS reconciliation, and `validate_planning` warns whenever a
plane sets `flow_coef` on a zone with `flow_lines`.  The decoupled form
is an exogenous requirement: a per-stage/block `alpha` schedule holding
the expected corridor flow or a fixed MW contingency on the corridor.
In the PCP the whole north-special chain (`SpecialCPFTxFlow`: Tx ≥ Σ
southward flow on Jadresic→Cumbres, LosChangos→Cumbres,
LosChangos→Jadresic; `SpecialCPF*North_Definition`: Req ≥ Tx + RHS;
`SpecialCPF/CSF/CTFNorth(LW)`: provision equalities with unit factors
0.2–0.69) has `Include in ST Schedule = 0`; its dated RHS values (3,
−19.36, 163, 100.64, 101) cover only 2023-12-08/09, and no `Special*`
row has a dual in the 2024–2026 history.  A time-varying north
requirement is therefore a dated `alpha` schedule (test: `[[103],
[-19.36]]` gives R = 103, then 0 after the floor).

**Unit convention.**  CEN publishes $\beta, \gamma$ per GW and GVAs
with the requirement in MW; gtopt's coefficients are per MW and MWs:
`demand_coef` $= -\beta/1000$, `inertia_coef` $= -\gamma/1000$,
`contingency_coef` $= \delta$, `alpha` $= \alpha$.

**CPF+@10s set (B.2), used by PLEXOS since 2026-03**
($`\text{REQ} \ge \alpha - \beta\,\text{Gen} - \gamma\,I + \delta\, \text{MaxInj}`$):

| k | $\alpha$ | $\beta$ | $\gamma$ | $\delta$ |
|---|---------:|--------:|---------:|---------:|
| I | 516.000 | 36.600 | 12.300 | 1.250 |
| II | 339.464 | 23.500 | 9.986 | 1.250 |
| III | 315.500 | 26.733 | 5.000 | 1.000 |
| IV | 184.750 | 17.071 | 3.886 | 1.000 |
| V | 249.160 | 20.640 | 2.414 | 0.732 |
| VI | 149.557 | 13.286 | 1.819 | 0.730 |
| VII | 468.500 | 36.600 | 13.300 | 1.450 |
| VIII | 291.964 | 23.500 | 10.986 | 1.450 |
| IX | 280.500 | 26.733 | 6.000 | 1.200 |
| X | 149.750 | 17.071 | 4.886 | 1.200 |
| XI | 219.160 | 20.640 | 3.164 | 0.928 |
| XII | 117.843 | 13.286 | 2.569 | 0.930 |

CPF+@5m: $`\text{REQ} \ge 4.125 - 10.75\,\text{Gen} + 1.0912\, \text{MaxInj}`$
(the printed (B.3) is superseded).  CPF−:
$`\text{REQ} \ge -80 - 4\,\text{Gen} + 0.96\,\text{MaxLoad}`$ (since
2026-07; MaxLoad over the listed BESS charges).  With the PLEXOS values
of 2026-11-07 h14 (Gen 9.643 GW, I 37.697 GVAs, MaxInj 300 MW,
MaxLoad 200 MW) the planes give 179.255 / 227.823 / 73.428 MW, the
PLEXOS requirements (test
`test_reserve_dynamic_requirement.cpp`).

**Contingency candidates.**  Each candidate $j$ of `urcontingencies`
(`drcontingencies`) gives one row

```math
C_{z,b} \;\ge\; \sum_{g} a_{jg}\, p_{g,b} + \sum_{d} a_{jd}\, \ell_{d,b} +
 \sum_{l} a_{jl}\, f_{l,b} + o_{j,b}
 \;\Big[\, + \sum_{g} a_{jg} \sum_{p \in \mathcal{P}_{g,z}} r_{p,b}
 \Big]
```

and `contingency_generators` / `contingency_demands` are singleton
candidates.  A member listed twice in one candidate (or a line repeated
in `flow_lines` of a plane) contributes both terms: the coefficients of
a row are summed per column, so the row and the reported binding plane
are the same expression.  This is the PLEXOS `<unit>_Comparison` row exactly: in PCP
2026-11-07 every row is
`MaxInjection_SEN − Σ_{modes} p − limited_generation_group ≥ RHS`
(e.g. `NEHUENCO_1_GNL`: 21 mode generators, RHS 8.4; `TxJadresic`: the
flow of `Jadresic500->Jadresic220`; `BAT_*_ComparisonUp`: battery
generation), with `limited_generation_group` = Σ PMGD generation − BESS
charge.  The bracketed term (the lost unit also loses the reserve it
carries, $C \ge p + r$) is added only with
`contingency_includes_reserve: true`; PLEXOS PCP has no provision term
in any `*_Comparison` row, so it is off by default.  With it on, a unit's
own reserve raises the requirement one-for-one and has no net value for
that zone (test: 200 MW of cheap headroom on the largest unit drops from
200 to 0 MW of provision).

**Equality balance (`requirement_sense: "eq"`).**  The balance row
becomes an equality, with a surplus column $e_{z,b} \ge 0$ priced at
`ursurplus_cost` when given:

```math
\sum_{p} \gamma_p\,\phi_{p,z}\, r_{p,b} + q_{z,b} - e_{z,b}
 \;=\; R_{z,b} \;(\text{or } \overline{R}_{z,b})
```

This is PLEXOS `CPF_UpMinProvision` / `CPF_DownMinProvision` (Sense 0:
provision + VoRS (10 000 \$/MW) − Requirement − Slack (1 \$/MW) = 0).
With a fixed requirement it pins the provision (no surplus cost) or
prices the excess (test: a 150 MW floor offer on a 100 MW requirement
gives 50 MW surplus).  With planes, $R$ is a free column above its
planes, so the excess lifts $R$ at no cost: `"eq"` is then equivalent
to `"ge"`, exactly as in PLEXOS (whose requirement variable costs 0),
and no surplus column is built (`validate_planning` warns when
`ursurplus_cost` / `drsurplus_cost` is set on such a zone).  The CEN
`CSF_{RS,LW}_Def` rows are not
requirements but definitions (`CSF_RS_Requirement` := Σ provision,
used by `MAXCSF_*` caps); they map to a UserConstraint or PAMPL
expression, not to `requirement_sense`.

**Outputs (planes mode).**  $R$ and $C$ are bounded only from below, so
any value between the planes and the free provision is optimal when they
have no cost.  `urequirement_sol` and `urcontingency_sol` therefore
report $\max(\text{floor}, \max_k \text{plane}_k)$ and
$\max(0, \max_g \text{candidate}_g)$ at the solution, with the reported
$C$ inside the planes.  Besides `urequirement_sol` and
`urequirement_dual` ($\mu$, the reserve price of the balance row),
`ReserveZone/` gets `urplane<k>_dual` (dual $\mu_k$ of plane row $k$,
$k = 1..24$), `urplane_binding_sol` (1-based index of the plane with
the largest value at the solution, 0 when the floor sets $R$),
`urshortage_sol`, `urcontingency_sol`, `inertia_sol` and, in the
PLEXOS-compat mode, `dsys_sol`; the down direction uses `dr*`.  Since
$\sum_k \mu_k = \mu$ on the binding planes, the marginal requirement
cost of any plane term $x$ is $\sum_k \delta^x_k \mu_k$; e.g. the
`Generation_Calculation` credit of the PLEXOS form is
$`\sum_z \sum_k \beta_{z,k}\,\mu_{z,k}/1000`$, read directly from the
plane duals.

**Requirement coupling and the reserve credit.**  A requirement that
depends on an endogenous column $x$ puts $\sum_k \delta^x_k \mu_k$ into
the reduced cost of every column that defines $x$, and from there into
the LMP of every bus those columns inject at.  `validate_planning`
reports each such channel of a zone with planes — `load_term:
"endogenous_generation"`, `flow_coef` on `flow_lines`, `inertia_term:
"endogenous"`, `inertia_term: "commitment"` when any Commitment is
relaxed, line contingency candidates (signed flow) and
`contingency_includes_reserve` — with a warning that it can produce a
negative LMP credit ($`\beta\,\mu`$ per MWh).  `model_options.
reserve_coupling` = `"warn"` (default) / `"error"` / `"off"` selects the
handling.  The generator contingency $`C \ge a\,p_g`$ is not reported: it
raises the largest unit's cost ($\delta^C > 0$).  The commitment
inertia is reported only with a relaxed Commitment: an integer $u$ is
fixed when the duals are computed, but a continuous $u$ is tied to the
dispatch by $p_{\min} u \le p$.

The credit is written natively per zone and block:

```math
\texttt{reserve_credit}_{z,b} = \ell_z \sum_{k} \delta^D_{k,b}\,\mu_{k,b}
\quad [\$/\text{MWh}],
\qquad
\texttt{flow_credit}_{z,b} = \sum_{k} \delta^F_{k,b}\,\mu_{k,b},
```

```math
\texttt{credit_transfer}_{z,b} = \texttt{reserve_credit}_{z,b}
 \cdot \frac{D_{z,b}}{\ell_z}\,\Delta t_b \quad [\$].
```

`reserve_credit` is the uniform shift of every bus LMP produced by the
endogenous load term ($D$ counts all generation, so the same value at
every bus; the system total over zones is $\sum_z$
`reserve_credit`$_z$); it is 0 with the default exogenous load term.
`flow_credit` is the extra spread $\lambda_B - \lambda_A$ across each
`flow_lines` corridor.  `credit_transfer` is the money moved through
the credit (credit × generated energy).  Test: plane
$`516 - 0.0366\,D`$, $\ell = 1.025$, $\mu = 20$: `reserve_credit`
$= -0.0366 \cdot 1.025 \cdot 20 = -0.7503$ \$/MWh, equal to the LMP shift of
the marginal 60 \$/MWh unit; 0 in the exogenous case.

#### Extended Provision Model (CEN SSCC)

- **Effectiveness factors** (minuta (A.3)–(A.12)): one up column $r_p$
  enters each zone $z$ of `reserve_zones` with $`\gamma_p\,\phi_{p,z}`$,
  $\phi_{p,z}$ = `ur_zone_factors[z]` (default 1; 0 skips the zone).
  A single CPF+ variable serves the 5 min, 10 s and normal-operation
  requirements with unit-specific factors.
- **Shared headroom** (A.23)–(A.24): provisions of one generator
  flagged `shared_headroom` share one pair of rows
  $p + \sum_p r^{\text{up}}_p \le \bar{P}u$ and
  $p - \sum_p r^{\text{dn}}_p \ge \underline{P}u$ (CPF + CSF + CTF).
  Batteries use the native rows above (`reserve_sustain_hours`).
- **Offline (cold) reserve** (A.19)–(A.22), CTF: `offline` drops the
  headroom row and, with a Commitment, adds
  $`r^{\text{up}} + \bar{r}\,u \le \bar{r}`$, i.e. $r \le \bar{r}(1-u)$.
  The ceiling is $`\bar{r} = \min(\text{urmax}, \bar{P}_{t})`$, with
  $`\bar{P}_{t}`$ the maximum power of the unit in the block: a unit out
  of service gives no cold reserve.
- **Symmetry** (A.13): `symmetric` adds $r^{\text{up}} - r^{\text{dn}} = 0$;
  a side that is not offered in a block counts as 0, so neither is the other.
- **Inertia minima** (B.1): an InertiaZone requirement (§5.17).  The
  Norte Grande minimum that depends on the number of Guacolda units
  online uses `requirement_credits` (§5.17, "Commitment-dependent
  relief"), exactly as PLEXOS (`InertiaNRMin_D`,
  `InertiaCommitGuacolda2`).

#### Mapping: Minuta / PLEXOS → gtopt

| Minuta eq. | PLEXOS family | gtopt element.field |
|------------|---------------|---------------------|
| (B.2) | `CPF_Up10Calculation_I..XII` | `ReserveZone.urreq_planes` (12 planes) |
| (B.3) | `CPF_Up5Calculation` | `ReserveZone.urreq_planes` (1 plane) |
| (B.4) | `CPF_DownCalculation` | `ReserveZone.drreq_planes` |
| — | `Generation_Calculation` | `load_term`, `demand_load_factor` / `system_load` |
| (B.1) | `Inertia_Calculation_e1/e2` | `ReserveZone.inertia_zone` + `InertiaProvision` |
| (B.1) zonal | `InertiaNRMin_D/_N`, `InertiaCommitGuacolda(2)`, DV `InertiaGuacolda(2)` | `InertiaZone.requirement` + `requirement_credits` |
| — | `*_Comparison`, `BAT_*_Comparison(Up)` | `urcontingencies` / `drcontingencies` (or `contingency_generators` / `contingency_demands`) |
| — | `limited_generation_calculation` | members of every candidate (PMGD gens coef 1, BESS charge coef −1) |
| (A.1)–(A.2) | `CPF_{Up,Down}MinProvision`, `CPFN_*` | `ReserveZone.urmin` / `drmin` / `urreq` |
| (A.3)–(A.12) | `CPF_<unit>` coefficients | `ReserveProvision.ur_zone_factors` / `dr_zone_factors` |
| (A.13) | — | `ReserveProvision.symmetric` |
| (A.14)–(A.15) | Max Provision | `ReserveProvision.urmax` / `drmax` |
| (A.16)–(A.17) | `CSF_*_Def` | ReserveZone (`urreq`) + provisions |
| (A.18)–(A.22) | `CTF_*` | ReserveZone + provisions with `offline` |
| (A.23)–(A.24) | headroom rows | `ReserveProvision.shared_headroom`; Battery `reserve_sustain_hours` |
| — | `SpecialCPFTxFlow`, `SpecialCPF*North_Definition`, `SpecialCPF/CSF/CTFNorth(LW)` (all `Include in ST Schedule = 0` in PCP) | decoupled: a zone with a dated `alpha` schedule; PLEXOS-compat only: `flow_lines` + `flow_coef` |
| — | Reserve VoRS | `ReserveZone.urcost` / `drcost` (shortage) |
| — | `CPF_*MinProvision` Sense 0 + `*_Slack` | `requirement_sense: "eq"` + `ursurplus_cost` / `drsurplus_cost` |
| — | provision price | `ReserveProvision.urcost` / `drcost` |

#### Reactive and Fault-Level Reserve (opt-in, C71)

A reserve zone $z$ may also require reactive reserve and a minimum fault
level (`reactive_req`, `reactive_absorb_req`, `fault_level_req`,
`scr_min`; no field, no row).  Each quantity $\kappa \in$ {Q↑, Q↓, F}
has the form of the static requirement above (served column $\rho$,
objective constant, or a hard RHS) over the zone's provisions $p$, one
column $`y^{\kappa}_{p,s,t,b} \ge 0`$ per provision and quantity:

```math
\sum_{p \in \mathcal{P}_z} w^{\kappa}_{p}\, y^{\kappa}_{p,s,t,b}
\;-\; \text{scr}_{z,t,b} \sum_{i \in \mathcal{I}^{exp}_z} K_{i,t}
\;-\; \rho^{\kappa}_{z,s,t,b} \;\ge\; \min(Q^{\kappa}_{z,t,b}, 0),
\qquad 0 \le \rho^{\kappa}_{z,s,t,b} \le \max(Q^{\kappa}_{z,t,b}, 0)
```

with $Q^{Q\uparrow} =$` `reactive_req`, `$Q^{Q\downarrow} =$
`reactive_absorb_req` and, for the fault level (the SCR term only in F),

```math
Q^{F}_{z,t,b} = F^{min}_{z,t,b} + \text{scr}_{z,t,b} \sum_{i \in \mathcal{I}^{fix}_z} \overline{K}_{i,t} - S^0_{z,t,b}
```

($`\mathcal{I}_z`$ = `ibr_generators`, fixed ones on the RHS, expandable
ones with their capacity column $`K_i`$; $S^0$ = `fault_level_base`).  The
dual of the row is the price of voltage support [\$/MVAr·h] / system
strength [\$/MVA·h] and equals the shortage cost while $\rho < Q$.

Provision capability, $`S^{\kappa}_p`$ = `reactive_max` /
`reactive_absorb_max` / `fault_level_max` (defaults: Generator `qmax` /
\|`qmin`\| / `smax`, else the installed capacity):

```math
\begin{aligned}
&y^{\kappa}_{p} \le S^{\kappa}_p\, u_g && \text{committed unit (status } u_g\text{)}\\
&y^{\kappa}_{p} \le \kappa_p\, K_{g,t} && \text{expandable generator / bank}\\
&p_g \ge (\underline{p}_g / S^{\kappa}_p)\, y^{\kappa}_{p} && \text{uncommitted unit with } \underline{p}_g > 0\\
&0 \le y^{\kappa}_{p} \le S^{\kappa}_p && \text{otherwise}
\end{aligned}
```

$`\kappa_p`$ = \|q-limit\|/`capmax` with a Generator `qmax`/`qmin`, else 1
(a synchronous condenser is a `pmax: 0` generator whose capacity is its
MVA rating); a capacitor bank provides $`V_{min}^2 K_c`$ (its injection at
the lowest allowed voltage, as in the LinDistFlow model), static
reactive only (`reactive_kind = "dynamic"` zones exclude it).
Effectiveness $`w^{Q}_p`$ = `reactive_factor` (default 1); fault-level
contribution $`w^{F}_p`$ = `fault_level_factor`, default $`1/x''_{d,p}`$
(`xdpp`, 0.2 p.u.) for a synchronous machine and 1.5 for a grid-forming
battery (`battery`).

**AC-check calibration** (`ac_check_calibrate`, see
[monolithic §4.6](../methods/monolithic.md)): reactive — in each
AC-infeasible or low-$\lvert V\rvert$ block a virtual SVC holds the
zone's pilot (worst PQ) bus $k$ at $`V^{min}_k`$; its injection is the
deficit $`\Delta Q_{z,b}`$ and

```math
Q^{Q\uparrow}_{z,t,b} \leftarrow \max\Big(Q^{Q\uparrow}_{z,t,b},\;
\sum_p w_p\, y^{\star}_{p,b} + \Delta Q_{z,b} + \text{margin}\Big)
```

(monotone, so the passes terminate); unset $`w_p`$ =
$`(\partial V_k/\partial Q_p)/(\partial V_k/\partial Q_k)`$ from $B''^{-1}$
(fast-decoupled Q–V Jacobian, every bus but the reference PQ; a
source at the reference bus, whose $\lvert V\rvert$ is held, gets 0).
Fault level — first-order Z-bus superposition (Chu & Teng): with
$`Y = Y_{net} + \sum_g -j\,w^F_g S_g`$ over the provisions and the online
non-provision PV units ($`x''_d`$ 0.2 on `smax` / pmax) and $Z = Y^{-1}$,
the fault level at bus $k$ is
$`1/\lvert Z_{kk}\rvert = \sum_g \lvert Z_{kj(g)}\rvert\, y_g / \lvert Z_{kk}\rvert`$,
so $`w^{F}_p = \lvert Z_{kj(p)}\rvert\, w^{F,0}_p / \lvert Z_{kk}\rvert`$ per MVA
online and $`S^0_{z,b}`$ is the non-provision share ($k$ = pilot, else the
weakest IBR / zone bus; first pass only, user values kept).  The passes
cover the blocks $b$ the AC check solves (`ac_check_blocks`: all, or the
representative subset); `ac_check_calibrate = off` (default) leaves the
requirements and coefficients as given.
<!-- source: source/reserve_zone_ac_lp.cpp, source/reserve_provision_ac_lp.cpp, source/ac_check.cpp (calibrate) -->

#### Reserve Costs

- **Up-reserve provision cost**: $c_{p,t}^{\text{ur}} \cdot \omega_{s,t,b}$
  per MW of up-reserve provided
- **Down-reserve provision cost**: $c_{p,t}^{\text{dr}} \cdot \omega_{s,t,b}$
  per MW of down-reserve provided
- $`c^{\text{ur}}_{p,t}, c^{\text{dr}}_{p,t} \ge 0`$ are **direct provision
  costs** (wear and regulation VOM per MW·h held).  They exclude the
  opportunity cost, which the co-optimisation prices endogenously
  ($\mu_z = c^{\text{ur}}_p + (\lambda - c_g)^+$ for a unit whose headroom
  binds), and the fuel / CVNC already charged on $p$.  Negative values are
  rejected by `validate_planning` and by the LP builder.
- **Signed costs (opt-in).**  `allow_negative_cost: true` accepts
  $`c^{\text{ur}}_{p,t,b}, c^{\text{dr}}_{p,t,b} < 0`$ for operator
  formulations that put an expected-activation credit in the provision
  cost, e.g. the CEN PCP down reserve
  $`c^{\text{dr}} = (\mathrm{PCO} - \mathrm{CV} + \mathrm{CC} + \mathrm{Offer}^{-})\,\gamma^{-}`$
  (minute GM-DPRO Nº05-2026, eq. 9).  The column then needs a finite
  capability $`r \le \bar r_{p,t,b}`$ (`urmax` / `drmax`, enforced by
  validation and the LP builder), so the credit is bounded; the
  headroom rows $`p - \sum r^{\text{dn}} \ge P^{\min} u`$ and
  $`p + \sum r^{\text{up}} \le P^{\max} u`$ still bind.  A credit
  $`\lvert c^{\text{dr}}\rvert > c_g - \lambda`$ lifts a unit above
  its minimum load at a price $`\lambda < c_g`$ (out-of-merit energy
  bought for the credit).
- **Per-service pricing.**  A unit $g$ offering services $s \in \mathcal{S}_g$
  (CPF, CSF, CTF) with different costs is written with one provision $p_s$
  per service, each in its own zone and flagged `shared_headroom`:

```math
p_{g} + \sum_{s \in \mathcal{S}_g} r^{\text{up}}_{p_s} \le \bar{P}_g\,u_g ,\qquad
p_{g} - \sum_{s \in \mathcal{S}_g} r^{\text{dn}}_{p_s} \ge \underline{P}_g\,u_g ,\qquad
\text{cost} = \sum_{s} \big(c^{\text{ur}}_{p_s} r^{\text{up}}_{p_s}
                       + c^{\text{dr}}_{p_s} r^{\text{dn}}_{p_s}\big)\,\omega
```

  When the shared headroom binds, every service of the unit carries the same
  opportunity cost and the zone prices differ exactly by the cost gap
  ($\mu_{\text{CSF}} - \mu_{\text{CPF}} = c_{\text{CSF}} - c_{\text{CPF}}$;
  test `SSCC per-service cost: services share one headroom`).  A single
  provision listing several zones has one column counted in all of them
  (nested products) and pays its cost once.
- **Known SSCC variable-cost adders** (all optional, default off).  The
  objective coefficient of a provision column is

```math
\tilde c^{\text{ur}}_{p,t,b} = c^{\text{ur}}_{p,t,b} + c^{\text{pl,ur}}_{p,t,b}
  + \gamma^{\text{ur}}_{p,t,b}\,\big(c^{\text{act,ur}}_{p,t,b} + c^{\text{deg,ur}}_{p,t,b}\big),
\qquad 0 \le \gamma \le 1
```

  (down alike) with $c^{\text{pl}}$ = `ur_partload_cost` (part-load
  efficiency penalty), $\gamma$ = `ur_activation_factor` (MWh deployed per
  MW·h held), $c^{\text{act}}$ = `ur_activation_cost` (default: the
  generator SRMC $c_g$ for up reserve, 0 for down reserve — the fuel saved
  by deploying down reserve is not credited, so no coefficient is
  negative) and $c^{\text{deg}}$ = `ur_degradation_cost` (BESS
  degradation per MWh of deployed throughput).  The deployment is an
  expectation priced in the objective; the deployed energy is not
  dispatched.  Each term $\times r$ is written separately
  (`{up,dn}_{partload,activation,degradation}_cost_sol`, \$/h) so that
  $\theta = $ known variable costs $+$ derived maintenance delta
  (`gtopt_usage`).  With the adders, the zone price of a unit with slack
  headroom is $\mu_z = \tilde c_p$.
- **Reserve failure cost**: $c_z^{\text{rfail}} \cdot \omega_{s,t,b}$
  per MW of unserved reserve (applies to both up and down shortages)

### 5.9 bis Reserve Market (Offer Book, Priority, Pay-as-Bid)

A `ReserveMarket` lays the offer book of a day-ahead reserve auction on the
reserve model of §5.9.  It creates no reserve variable of its own: a
*service* $s$ is one direction of one zone $z(s)$, and the reserve of
configuration $i$ in $s$ is the provision column $r_i$ of §5.9, which
enters the zone row with coefficient $c_{i,s}$ (provision × zone factor).
Hour $h$ falls in offer block $B(h)$ (`rules: "cen"`: 00–06, 06–10,
10–17, 17–21, 21–24; `generic`: `block_array`, default one block).

**Offers and caps.**  Offer $b_{i,s,B} \ge 0$ (price only); "−" services
are quoted per MW per event, the model uses $\hat b = b \gamma_s$.  The
cap of an offer is

```math
T_{i,s,B} = \begin{cases}
  \theta_{\tau(i),s} & \text{group of } i \text{ pivotal in } (s,B)\\
  \theta_{\tau(i),s}(1+m) + \delta_{s,B} & \text{otherwise}
\end{cases}
\qquad
\mathrm{RSI3}_{s,B} = \frac{Q_{s,B} - Q^{\text{top3}}_{s,B}}{\mathrm{Req}_{s,B}}
```

computed per auction day $D$ (all of $s$, $B$, $Q$, $\mathrm{Req}$, $T$
carry an implicit $D$; Bases SSCC v7 run one auction per operating day),
with $`\mathrm{Req}_{s,B}`$ the largest hourly requirement of block $B$ in
day $D$ (assumption pending CNE Res. Ex. 443/2020),
$\theta$ per technology $\tau$ and service, $Q$ the offered capacity
$\bar O$ of the eligible offers by business group, the three largest groups
pivotal when $\mathrm{RSI3} < 1$ (or the book's pivotal flags), $m$ =
`cap_margin` and $\delta$ the operator margin (confidential input, 0 when
absent).  Offers with $b > T$ are removed (and reported).  An offer
(capacity, pivotal flag) may carry a time scope `day` $= D$: it belongs
to the book of day $D$ only, so $Q$, $\bar O$, the caps and
$\mathcal B_{s,h}$ of day $D$ use only the rows in scope on $D$ (rows
without `day` are in every day's book; `offer_time_scope: false`
ignores the scope).  $\mathcal B_{s,h}$
is the set of configurations with a kept offer in $(s, B(h))$ of the
day $D(h)$ (bidders),
$\mathcal N_{s,h}$ every other provision of the zone (non-bidders).

**Offer bound and availability.**  For $i \in \mathcal B_{s,h}$:

```math
c_{i,s}\, r_{i,h} \le \bar O_{i,s}\, d_{i,h},\qquad
d_{i,h} = \min\!\Big(1, \frac{\bar P_{i,h}}{P^{\text{nom}}_i}\Big),\qquad
a_{i,h} = \min\big(\bar O_{i,s} d_{i,h},\; c_{i,s}\bar r_{i,h},\;
           c_{i,s}(\bar P_{i,h} - \underline P_{i,h})\big)
```

($a$ = deliverable offer; $\bar r$ the column bound, $\underline P$ the
committed minimum, $`\bar P_{i,h}`$ the generation column bound and
$`P^{\text{nom}}_i`$ the configuration's `nominal_capacity`, else the
largest $\bar P$ of the stage).  The offer bound is applied as the
column bound
$`r_{i,h} \le \min(\bar r_{i,h},\ \bar O_{i,s} d_{i,h} / c_{i,s})`$,
not as a row.  This is the default price-only book
(`reserve_market_options.offer_quantity_source = "availability"`):
offers carry a price and the quantity is the computed availability
$\bar O_{i,s} d_{i,h}$.  With `offer_quantity_source = "offer"` each
offer also carries $q_{i,s,B,D}$ = `mw`, a divisible maximum per hour of
its block $B$ and day $D$, and $\bar O_{i,s} d_{i,h}$ above is replaced
by $`\min(q_{i,s,B(h),D(h)}, \bar O_{i,s} d_{i,h})`$ (by $q$ alone
without a capacity row); $Q$ uses $`\min(q, \bar O)`$.

**Bidder priority.**  Both clearing rules give bidders priority over
non-bidders; they differ in how (`reserve_market_options.clearing_rule`):

- `hard_priority` (default) — **hard** priority.  Stage-1 cost on the
  reserve column (never on generation): $\varepsilon \hat b / T_{\max}$
  for a bidder (`bid_cost: "scaled"`; $\hat b$ with `"price"`) and
  $\varepsilon$ for a non-bidder, plus the priority cut per
  $(s, h)$

```math
\sum_{i\in\mathcal B_{s,h}} c_{i,s} r_{i,h} \;\ge\; \min(A_{s,h},\,
  \mathrm{Req}_{s,h}),\qquad
A_{s,h} = \sum_{i\in\mathcal B_{s,h}} a_{i,h}\,u_{i,h}
```

  with $u$ the commitment status (`priority_rhs: "committed"`, default;
  a unit without commitment counts as $u = 1$) or $u \equiv 1$
  (`"constant"`).  With one binary $z_{s,h}$ and the constant
  $\bar A_{s,h} = \sum a_{i,h} \ge A_{s,h}$:

```math
\sum c\,r \;\ge\; A_{s,h} - \bar A_{s,h} z_{s,h},\qquad
\sum c\,r \;\ge\; \mathrm{Req}_{s,h}\, z_{s,h}.
```

  Since $c r_i \le a_i u_i$, $z = 0$ saturates the online bidders and
  $z = 1$ covers the requirement with bidders: the pair is exactly
  $\sum c r \ge \min(A, \mathrm{Req})$.  A plain row is emitted when the
  minimum is constant: no $u$ term ($\min(K, \mathrm{Req})$), the constant
  part $K \ge \mathrm{Req}$ ($\mathrm{Req}$), or $\bar A \le \mathrm{Req}$
  ($A$).  Under `committed` the right-hand side moves with $u$, so the
  cut never requires an offline bidder to be on; `constant` does force
  commitment.  Committing a bidder can still pay when its offer takes
  over part of the share an online bidder would hold back from energy;
  that cost is real redispatch (the cost of priority), not a penalty.
- `cap_penalty` (the CEN rule today, Bases SSCC v7) — **soft** priority,
  paid for with a cost distortion.  A bidder costs $\hat b$, a non-bidder
  the cap $\theta_{\tau(i),s}\gamma_s$ of its technology (a phantom cost:
  non-bidders are never paid it; a technology without $\theta$ for $s$
  takes $\max_\tau \theta_{\tau,s}$, with a warning).  No cut, no $z$;
  `priority_rhs` does not
  apply.  The phantom $\theta$ enters dispatch and commitment: units are
  committed or redispatched to avoid it (test
  `ReserveMarket tiny case: cap_penalty`).

**Minimum award (C72).**  With `min_mw` $m_s > 0$ (CEN CSF 5 MW) a bidder's award
is semi-continuous: $r \ge (m_s/c) y$, $r \le \bar r y$, $y \in \lbrace 0,1 \rbrace$
(`semicontinuous: false` drops it); an offer whose cap is below the
minimum is never awardable ($a = 0$, $r \le 0$).

**Stage 2 (pay-as-bid settlement, `settlement`, default on, monolithic).**  On a
clone of the solved stage-1 LP every column except the market's reserve
columns (and $y$, and the BESS split parts $r^{dis}$, $r^{chg}$) is fixed
at its stage-1 value (energy, commitment, $z$, state of charge).  A
bidding battery is reallocated like any bidder, its award bounded by the
reserve-energy rows with the stage-1 state of charge as a parameter.
Two LPs:

```math
\text{(a)}\;\; W_{s,h} = \max \sum y_{s,h}\ \ \text{s.t.}\
  \sum_{\mathcal B} c\,r \ge y_{s,h},\ 0\le y_{s,h}\le \mathrm{Req}_{s,h},
\qquad
\text{(b)}\;\; \min \sum_{\mathcal B} \hat b\,c\,r + \nu \sum_{\mathcal N} c\,r
  \ \ \text{s.t.}\ \sum_{\mathcal B} c\,r \ge W_{s,h}
```

subject to every stage-1 row (zones, headroom, user constraints).  (a)
is $\min(\sum D_i, \mathrm{Req})$ with $D_i = \min(\bar O d, H_i)$, $H$ the
headroom stage 1 left, computed jointly for shared headrooms.  The award
of offer $(i,s)$ is $c r$; its payment $\hat b c r \Delta t$;
non-bidders are not paid ($\nu$ = `settlement_nonbidder_cost`, a
tie-break).  Outputs: `ReserveMarket/{stage1_award, award, payment}` per
offer, `{requirement, bidder_mw, clearing_price, payment_total}` per
service and the `priority` row duals.  See
[Reserve Market](../reserve-market.md).

### 5.10 Hydro Cascade Constraints

The hydro cascade models a network of junctions (hydraulic nodes) connected
by waterways, with reservoirs for water storage. This formulation extends
classical hydrothermal coordination models [[5]](#ref5) [[6]](#ref6)
[[7]](#ref7) to support multi-scenario expansion planning.

#### Junction Water Balance

At each junction $j$, the water balance ensures conservation:

```math
\sum_{w \in \mathcal{W}_j^{\text{in}}} (1 - \lambda_w) \, \varphi_{w,s,t,b}
\;-\; \sum_{w \in \mathcal{W}_j^{\text{out}}} \varphi_{w,s,t,b}
\;+\; \sum_{f \in \mathcal{F}_j^+} Q_f
\;-\; \sum_{f \in \mathcal{F}_j^-} Q_f
\;+\; \sum_{r \in \mathcal{R}_j} d_{r,s,t,b}
\;-\; \sum_{u \in \mathcal{U}_j^{\text{intake}}} \tilde{\varphi}_{u,s,t,b}
\;+\; \sum_{u \in \mathcal{U}_j^{\text{tail}}} \tilde{\varphi}_{u,s,t,b}
\;-\; \delta_{j,s,t,b}
\;=\; 0
\qquad \forall \; j, s, t, b
```

where:
- $\lambda_w$ is the waterway transport loss factor
- $Q_f$ is a fixed exogenous inflow or outflow: the flow column
  $`q_{f,s,t,b}`$ pinned to the `discharge` schedule $`\mu_{f,s,t,b}`$.
  A **priced flow** (`Flow.fcost` = $`c_f`$ set) is instead the band
  $`0 \le q_{f,s,t,b} \le \mu_{f,s,t,b}`$ ($`+\infty`$ without a
  `discharge`) with objective coefficient $`c_f\,\omega_{s,t,b}`$: a
  costed slack (PLEXOS non-physical inflow) the LP draws from only while
  the water is worth more than $`c_f`$.  `--lp-reduction` folds only the
  pinned flows into the balance RHS; SDDP apertures move a priced flow's
  upper bound only.  Before #1161 a `discharge` forced the column
  even with `fcost`.
  <!-- source: source/flow_lp.cpp (FlowLP::add_to_lp, update_aperture) -->
- $d_{r,s,t,b}$ is the net extraction/injection from reservoir $r$
- $\tilde{\varphi}_{u,s,t,b}$ is the **built-in turbine flow** column (units
  m³/s) owned by turbine $u$ in built-in waterway mode, when the turbine's
  `junction_a` debits junction $j$ ($\mathcal{U}_j^{\text{intake}}$) and its
  optional `junction_b` credits junction $j$ ($\mathcal{U}_j^{\text{tail}}$).
- $\delta\_{j,s,t,b}$ is the **drain** column [m³/s], present only when
  `Junction.drain = true`: $0 \le \delta\_{j,s,t,b} \le \overline{\delta}\_j$
  (`drain_capacity`, default $+\infty$), with objective coefficient
  $c_j^{\text{drain}} \cdot \omega\_{s,t,b}$ (`drain_cost`, \$/(m³/s)·h,
  default 0).  The cost goes through the same block weight as
  `Waterway.fcost` and `Reservoir.spillway_cost` (probability × discount ×
  duration / `scale_objective`), so a costed junction drain and the
  equivalent `_ver` waterway to a free sink build the same LP.  Before
  2026-11 `drain_cost` entered the objective raw (no duration, probability
  or discount).
  <!-- source: source/junction_lp.cpp (JunctionLP::add_to_lp) -->

**Built-in waterway turbine.** When a `Turbine` element sets `junction_a`,
the turbine owns its own per-block flow column and the separate `Waterway`
element can be omitted (mode priority: `flow` > `junctions` > `waterway`).
The same conversion row `power = efficiency · production_factor · flow`
applies — only the source of `flow` changes.  When `junction_b` is unset,
the carried flow drains out of the system (terminal / run-to-sea plants —
no synthetic ocean junction needed).

**Outflow waterway.** A `Waterway` may also leave `junction_b` unset; it
then debits `junction_a` and drains the carried flow out of the modelled
system, mirroring the turbine's terminal-drain behaviour.  Useful for
spillage arcs (e.g. PLEXOS `Vert_*`) when the flow needs to remain
visible / accountable rather than collapsed onto a `Junction.drain`
column.

#### Autoregressive Inflows (opt-in, `Flow.inflow_model`)

By default the exogenous inflow $Q_f$ is data: the flow column is
pinned by bounds to the `discharge` schedule $\mu_{f,s,t,b}$.  When a
`Flow` carries `inflow_model = {type: "ar1", phi, sigma}`, the inflow
becomes an AR(1) state (NEWAVE / PSR-SDDP style): the column
$q_{f,s,t,b}$ is released to $(-\infty, \infty)$ and pinned instead by
the per-block recursion row

```math
q_{f,s,t,b} \;-\; \phi_f \, \ell_{f,s,t}
\;=\; \mu_{f,s,t,b} \;-\; \phi_f\,\mu_{f,s,t-1}^{\text{ref}}
\;+\; \varepsilon_{f,s,t}
\qquad \forall \; b,
```

where $\ell_{f,s,t}$ is the lagged inflow — the previous stage's
last-block column within a phase, or a dependent `inflow_lag` column
linked to the previous phase's registered `inflow` state variable at a
cross-phase (SDDP) boundary — and $\varepsilon = 0$ on the forward
path (the schedule is the realization; backward apertures rewrite the
row RHS with their own hydrology).  With the lag at its reference the
row reproduces $q = \mu$ exactly, so the deterministic LP is
value-identical to the pinned formulation; the gain is that SDDP
Benders cuts acquire $\partial V/\partial q_{t-1}$ coefficients.
Full derivation and cut-validity argument:
[`sddp-ar-inflows.md`](sddp-ar-inflows.md).

#### Waterway Flow Bounds

```math
\underline{Q}_{w,t} \;\leq\; \varphi_{w,s,t,b} \;\leq\; \overline{Q}_{w,t}
\qquad \forall \; w, s, t, b
```

**Soft minimum flow (`fmin_fcost`).**  When the waterway has a floor
$`\underline{Q}_{w,t,b} > 0`$ and a positive `fmin_fcost`
$`c^{\text{fmin}}_{w,t,b}`$ [\$/(m³/s·h)] (an ecological or river flow
that may be breached under drought), the lower bound of
$`\varphi_{w,s,t,b}`$ is relaxed to 0 and the floor becomes a row with
an unserved slack:

```math
\varphi_{w,s,t,b} + u_{w,s,t,b} \;\ge\; \underline{Q}_{w,t,b},
\qquad 0 \le u_{w,s,t,b} \le \underline{Q}_{w,t,b}
```

$`u_{w,s,t,b}`$ costs $`c^{\text{fmin}}_{w,t,b}\, \omega_{s,t,b}`$, as the
soft `pmin` of a generator.  Without `fmin_fcost` the floor stays a hard
column bound.
<!-- source: source/waterway_lp.cpp (soft fmin) -->

**Inflow-driven minimum flow (`fmin_rule`, `axis = "inflow"`).**  The
floor may be a function of the same-stage natural inflow
$`Q_{s,t,b} = \sum_{f \in F_w} q_{f,s,t,b}`$ of a set $`F_w`$ of Flows
(or its stage duration-weighted mean $`\bar Q_{s,t}`$):

```math
\underline{Q}_{w,s,t,b} = \min\bigl(\overline{Q}_{w,t,b},\;
  g_w(Q_{s,t,b})\bigr), \qquad
g_w(Q) = \operatorname{clamp}\bigl(a_i + k_i Q,\; F^{lo}_w, F^{hi}_w\bigr)
```

with $`g_w`$ piecewise linear (the `bound_rule` segments).  The same
rule exists for the hard minimum of a water right (`FlowRight.fmin_rule`,
§5.13.1).

*Month filter and combination.*  With segment `months`, the rule of
stage $`t`$ is $`g_{w,m(t)}`$, built from the segments listed for the
stage's calendar month $`m(t)`$ only; when $`m(t)`$ has none the rule is
inactive and $`\underline{Q}_{w,s,t,b} = \underline{Q}^{0}_{w,t,b}`$, the
element's own `fmin`.  With `combine = "max"` the active rule raises the
own floor instead of replacing it:

```math
\underline{Q}_{w,s,t,b} = \min\Bigl(\overline{Q}_{w,t,b},\;
  \max\bigl(\underline{Q}^{0}_{w,t,b},\; g_{w,m(t)}(Q_{s,t,b})\bigr)\Bigr).
```

Both choices depend only on the stage (its month) and on the same
pinned $`\hat q`$, so everything below — data-only evaluation,
convexity and cut validity — holds unchanged.

*Convexity.*  $`g_w`$ is in general neither convex nor concave (the cap
makes a ramp non-convex as a constraint $`\varphi \ge g_w(Q)`$ in
$`Q`$).  It never enters the LP as a row in $`Q`$: in every LP the Flow
discharge columns are pinned by their bounds ($`q = \hat q`$), so
$`g_w(\hat q)`$ is a number and the floor a column bound (or the RHS of
the soft-floor row).  Each LP is therefore the original LP with
different data, and is convex for any $`g_w`$.  A rule on a Flow that is
not pinned — an AR inflow (`inflow_model`) or a priced flow (`fcost`, a
decision band) — is refused at build.

*Non-anticipativity and cut validity.*  $`\hat q`$ is the inflow of
the stage being decided — the same information the stage LP already
uses in its water balance (hazard–decision timing) — and the floor is
recomputed whenever $`\hat q`$ is: at build from the scenario's
schedule, and under SDDP after every backward aperture and every
sampled forward realization overwrites the Flow bounds
(`FlowLP::update_aperture`, then `apply_inflow_bound_rules`).  The
aperture LP of stage $`t`$ for realization $`\xi`$ is thus exactly
$`Q_t(x_{t-1}, \xi)`$ with the floor $`g_w(\hat q(\xi))`$, its dual
gives a valid subgradient of $`Q_t(\cdot, \xi)`$ in the state, and the
cut $`\sum_\xi p_\xi\,[Q_t(\bar x,\xi) + \pi_\xi^\top (x - \bar x)]`$
under-estimates $`\mathcal{Q}_t`$ (the usual SDDP argument, unchanged:
the data randomness only changed which bounds each $`\xi`$ carries).
The rule is never indexed by scenario id: a scenario-indexed floor
would let a stage use the future of its scenario (e.g. "this is the
year that turns out dry"), which is anticipative.  A Flow with
`inflow_model` (AR(1), [`sddp-ar-inflows.md`](sddp-ar-inflows.md)) is
refused: there $`q`$ is an LP variable driven by the lagged-inflow
state, $`g_w`$ would become a non-convex function of the state, and the
cuts would lose validity.  PLP precedent: `genpdmaule.f`
`friego_corr = min(1, …QAflMaule…)`, recomputed per aperture in the RHS.
<!-- source: source/inflow_bound_rule.cpp, source/waterway_lp.cpp (fmin_rule) -->

#### Flow Ramp and Daily Band (`flow_ramp`)

A `Waterway` or `Turbine` with `flow_ramp` limits the change of its
flow $`q_b`$ [m³/s] (the waterway flow, the built-in turbine flow, or
the flow of the waterway a turbine sits on) between consecutive blocks
$`b-1, b`$ of a **chronological** stage, $`\Delta h_b`$ [h] being the
real length of block $`b`$:

```math
q_b - q_{b-1} - s^{+}_b \le R^{up}\,\Delta h_b, \qquad
q_{b-1} - q_b - s^{-}_b \le R^{dn}\,\Delta h_b .
```

$`q_{-1}`$ of the first block is $`q_{N-1}`$ of the same stage on a
periodic stage (wrap), the last block of the previous stage when it is
in the same LP, the constant `initial_flow` at the horizon start (moved
to the right-hand side), and absent at an SDDP / cascade phase boundary.
The daily band adds, per 24 h day $`d`$ (by `Stage.start_hour` + block
start time), two free columns $`M_d, m_d`$:

```math
q_b \le M_d,\quad q_b \ge m_d \quad (b \in d), \qquad
M_d - m_d - s^{B}_d \le B .
```

The slacks $`s \ge 0`$ exist only in soft mode, priced
$`c\,\sum_{b} \pi_b\,\Delta_b`$ with $`c`$ = `penalty` [\$/(m³/s·h)]
(default `VOLL` $`\times`$ `energy_factor`, the energy value of the
water: the elastic penalties are energy-valued); $`s^B_d`$ is priced over
every block of its day.  Hard rows by default.  A non-chronological
(load-duration) stage gets no row; `model_options.use_flow_ramp = false`
builds none.  The rows are within one stage (or one phase LP), so they
add no state variable and leave the SDDP cuts unchanged.
<!-- source: source/flow_ramp_lp.cpp, source/waterway_lp.cpp, source/turbine_lp.cpp -->

#### Waterway Travel Time (Routing)

With `travel_time` $`\tau_w > 0`$ h and `model_options.use_water_travel_time`
true (default false: the travel times are unvalidated, own calculations
only), in `method = monolithic`, and on periodic stages under every
method with `periodic_water_travel` (**Periodic stages** below; the
load-duration stages of SDDP / cascade keep instantaneous links),
the downstream junction is credited with the
**arrival** $`a_{w,s,t,b}`$ [m³/s] instead of the release
$`\varphi_{w,s,t,b}`$: the term $`(1-\lambda_w)\,\varphi`$ of the
`junction_b` balance becomes $`(1-\lambda_w)\,a`$, while `junction_a`
still debits $`\varphi`$.  The floors of the waterway (`fmin`, soft
`fmin`, `fmin_rule`) keep bounding the release $`\varphi`$.  Times are hours from the start of stage
$`t`$; block $`b`$ spans $`[t_0^b, t_1^b]`$, release sources $`j`$
(blocks of $`t`$ and of the earlier stages of the same phase) span
$`[s_j, e_j]`$, and the phase-local chain opens at $`P \le 0`$ with an
incoming in-transit volume $`V^{in}_w`$ [hm³].

**Lag mode** (`travel_mode = lag`, pure translation, exact time overlap):

```math
a_{w,s,t,b} = \sum_j \varphi_{w,s,j}\,
  \frac{\bigl|[t_0^b-\tau_w,\,t_1^b-\tau_w] \cap [s_j, e_j]\bigr|}{t_1^b - t_0^b}
  + \frac{V^{in}_w}{\alpha\,\tau_w}\,
  \frac{\bigl|[t_0^b-\tau_w,\,t_1^b-\tau_w] \cap [P-\tau_w, P]\bigr|}{t_1^b - t_0^b}
```

```math
X_{w,s,t} = \alpha \sum_j \varphi_{w,s,j}\,
  \bigl|[D_t-\tau_w,\,D_t] \cap [s_j, e_j]\bigr|
  + \frac{V^{in}_w}{\tau_w}\,\bigl|[D_t-\tau_w,\,D_t] \cap [P-\tau_w, P]\bigr|
```

$`\alpha = 0.0036`$ hm³/((m³/s)·h), $`D_t`$ the stage duration and
$`X_{w,s,t}`$ the water still in transit at the stage end (`transit`).
With hourly blocks and $`\tau_w = n + f`$:
$`a_t = (1-f)\,\varphi_{t-n} + f\,\varphi_{t-n-1}`$ — the integer lag
$`\varphi_{t-\tau}`$ of Orero & Irving (1998) and DESSEM `TVIAG` type 1
when $`f = 0`$.  Mass balance:
$`\alpha\sum_b \Delta_b \varphi_b + V^{in} = \alpha\sum_b \Delta_b a_b + X`$.

**Buffer mode** (`travel_mode = buffer`, $`n`$ = `travel_buffers` linear
reservoirs, $`k = \tau_w/n`$, implicit Euler):

```math
S_{i,b}\,(1 + \Delta_b/k) - S_{i,b-1} - \alpha\,\Delta_b\,I_{i,b} = 0,\quad
I_{1,b} = \varphi_b,\;\; I_{i,b} = \frac{S_{i-1,b}}{\alpha k},\quad
a_b = \frac{S_{n,b}}{\alpha k}
```

(Muskingum with $`X = 0`$ per buffer; a Nash cascade of mean delay
$`\tau_w`$.)  Each buffer is a storage of the common base (§ storage
balance, `StorageLP`; class `<Link>Buffer<i>`, e.g. `WaterwayBuffer1`):
its balance $`S_{i,b} = S_{i,b-1} + \alpha\,\Delta_b\,(I_{i,b} - Q_{i,b})`$,
start level and cross-phase state are the storage rows, and the routing
adds only the linear outflow law $`Q_{i,b} = S_{i,b}/(\alpha k)`$
(row `outflow`), with $`I_{i+1,b} = Q_{i,b}`$ and $`a_b = Q_{n,b}`$.
Eliminating $`Q`$ gives the implicit-Euler step above.

**Boundary conditions.**  At the horizon start
$`V^{in} = \alpha\,\tau_w\,Q^0_w`$ (lag) or $`S_{i,0} = \alpha\,k\,Q^0_w`$
(buffer), with $`Q^0_w`$ = `initial_transit_flow` (steady state; 0 when
unset).  Across a phase boundary $`V^{in}`$ (resp. $`S_{i,0}`$) is a
dependent column linked to the previous phase's $`X`$ (resp.
$`S_{i,\text{last}}`$) StateVariable, exactly like a reservoir
`eini`/`efin`.  The in-transit water at the end of the horizon is left
in $`X`$ (no terminal credit).
Both carry the energy factor of a reservoir state (5 MWh/hm³, the
default production factor), so their elastic slack is priced at VOLL
(`demand_fail_cost`) × 5 MWh/hm³ (§6.13).
<!-- source: source/water_travel_route.cpp (add_lag / add_buffer), include/gtopt/water_travel_buffer.hpp, include/gtopt/state_chain.hpp -->

**Periodic stages** (`model_options.periodic_water_travel = true`;
default false, unvalidated like the travel times themselves).  On a block-sampled periodic stage $`t`$ (`Stage.periodic`,
default `period_hours` set: a typical day / week of real length
$`P_t`$ standing for $`n_t = D_t / P_t`$ repetitions) the release
history before the stage start is the period itself, so the delay
wraps around the period.  Lag mode:

```math
a_{w,s,t,b} = \sum_j \varphi_{w,s,j} \sum_{m=0}^{\lceil\tau_w/P_t\rceil}
  \frac{\bigl|[t_0^b-\tau_w,\,t_1^b-\tau_w] \cap [s_j - mP_t,\, e_j - mP_t]\bigr|}{t_1^b - t_0^b}
```

with $`j`$ the blocks of stage $`t`$ only and real times
($`t_1^b - t_0^b = \Delta_b\,P_t/D_t`$).  With hourly blocks and
$`\tau_w = n + f`$:
$`a_b = (1-f)\,\varphi_{(b-n) \bmod N} + f\,\varphi_{(b-n-1) \bmod N}`$.  $`\tau_w \ge P_t`$ folds by itself
(the steady arrival only sees $`\tau_w \bmod P_t`$; one warning per
link).  Buffer mode runs the cascade in its periodic steady state,
$`S_{i,-1} := S_{i,N-1}`$:

```math
S_{i,b} - S_{i,(b-1) \bmod N} - \alpha\,\Delta^{r}_b\,(I_{i,b} - Q_{i,b}) = 0,\qquad
Q_{i,b} = \frac{S_{i,b}}{\alpha k}
```

on real steps $`\Delta^r_b`$ (stage-local level columns of the class
`<Link>Buffer<i>`; the circulant system has one periodic solution for
$`k > 0`$).  Summing either form over the period gives
$`\sum_b \Delta^r_b\,a_b = \sum_b \Delta^r_b\,\varphi_b`$: per period
the water arriving equals the water released, exactly for a steady
periodic day, so no $`V^{in}`$, no initial transit flow and **no state
variable** are needed and the rows are valid in SDDP / cascade phase LPs
(the cut dimension does not grow).  The column

```math
X_{w,s,t} = \alpha \sum_j \varphi_{w,s,j} \sum_m
  \bigl|[P_t - \tau_w,\, P_t] \cap [s_j - mP_t,\, e_j - mP_t]\bigr|
```

(output `transit`) is the steady volume in transit at the period boundary; it is
not a state, and in a monolithic LP it is the incoming $`V^{in}`$ of a
chronological stage that follows in the same phase (a later phase
starts with an empty channel).  Load-duration stages (not periodic)
have no time order: the only consistent long-run effect of a delay is
the steady state, arrival = release, i.e. the instantaneous link — a
documented no-op under SDDP / cascade.  `periodic_water_travel = false`
(default) keeps the earlier rules (a periodic stage chained like a
chronological one in monolithic; nothing under SDDP / cascade).  PLP
load-duration blocks cannot represent a delay; the monolithic hourly UC
and PLP-style stages built on a cyclic typical day can.
<!-- source: source/water_travel_route.cpp (add_lag_periodic / add_buffer_periodic, periodic_water_travel_stage) -->

**Other water links.**  The same routing rows (lag or buffer, with
their own `transit` / `buffer_i` states) replace the direct
`junction_b` credit of every other link that moves water downstream,
with the link's release $`\varphi`$ and credit factor:

- Turbine in built-in mode (`junction_a`/`junction_b`): $`\varphi`$ =
  turbined flow, credit 1; generation still follows the release.
- Reservoir spill to `spill_junction` (`spill_travel_*` fields):
  $`\varphi`$ = spill (drain) flow, credit 1.
- FlowRight with `junction_b`: $`\varphi`$ = non-consumptive served
  flow (or its stage-uniform `qeh`) plus the bypass flow, credit 1.
- Filtration: the seepage flows on a Waterway and uses its fields.

Several release columns per block (FlowRight return + bypass) enter
the window sums with coefficient 1 each.

#### Regulation Ponds (`Turbine.regulation_*`)

<!-- source: source/system_regulation_ponds.cpp -->

With `model_options.regulation_ponds = cyclic`, a turbine $`u`$ with
`regulation_volume` $`V_u`$ [hm³] and pond energy
$`E_u = V_u\,\kappa_u / 0.0036`$ MWh (or `regulation_energy`) of at
least `regulation_pond_min_mwh` gets a reservoir $`r(u)`$ on its intake
junction $`j`$.  It is an ordinary reservoir of this section: the intake
balance gains the reservoir's extraction, so with intake inflow
$`q^{in}_{j,b}`$ (natural inflow, upstream releases and delayed
arrivals), turbined flow $`q_{u,b}`$ and overflow
$`q^{spill}_{j,b}`$ (drain or spill waterway)

```math
v_{r,b} = v_{r,b-1}
  + 0.0036\,\Delta_b\,\bigl(q^{in}_{j,b} - q_{u,b} - q^{spill}_{j,b}\bigr),
\qquad
\underline{V}_u \le v_{r,b} \le V_u
```

closed per cycle (`regulation_cycle`): `daily` = `daily_cycle` plus a
24 h `cycle_window`, `weekly` = a 168 h `cycle_window` without a state
variable, `stage` = the stage close.  No volume crosses a phase, so the
same rows hold under SDDP.

#### Reservoir Volume Balance

Reservoir volume dynamics follow the same storage template as batteries:

```math
v_{r,s,t,b} = v_{r,s,t,b-1} \cdot (1 - \mu_r^h \, \Delta_b)
\;-\; \alpha_r \, d_{r,s,t,b} \cdot \Delta_b
\;-\; \alpha_r \, \text{spill}_{r,s,t,b} \cdot \Delta_b
```

where:
- $\mu_r^h$ is the hourly evaporation/seepage loss rate
- $\alpha_r$ is `flow_conversion_rate` [hm³/((m³/s)·h)]; an unset value
  resolves to $0.0036$ (before 2026-11 the JSON path fell back to $3.6$)
- $d_{r,s,t,b}$ is the net extraction from the reservoir [m³/s]
  (positive = water leaving for turbines)
- $\text{spill}\_{r,s,t,b}$ is the spillway discharge [m³/s]; the column
  exists only when `spillway_cost` is set (0 = free spill), bounded by
  `spillway_capacity` and costed at
  $c\_{r,t}^{\text{spill}} \cdot \omega\_{s,t,b}$ (\$/(m³/s)·h)

**Sign of the water value.**  The water value (dual of this row, in
\$/hm³) is zero while a full reservoir spills through a free exit.  When
every exit is priced at $c$ \$/(m³/s)·h, one more hm³ costs
$c / \alpha_r$ to discharge, so the water value of a spilling reservoir
is $-c/\alpha_r$: negative water values are a legitimate result, and
SDDP carries them through its cuts (`cases/reservoir_water_value`).
<!-- source: include/gtopt/storage_lp.hpp (StorageBase::add_to_lp),
     include/gtopt/reservoir_lp.hpp (flow_conversion_rate) -->

#### Spill Over the Blocks (`spill_profile`)

The blocks of a non-chronological stage have no order in time, so a spill
placed in chosen blocks has no physical meaning.  Under
`spill_profile = "auto"` (default) the spill $`w_{r,b}`$ [m³/s] of a
reservoir is one flow over such a stage, as in PLP:

```math
w_{r,b} = w_{r,b_0} \qquad \forall b \in \mathcal{B}_t
```

for each of its spill works (drain, drain of its junction, spill
waterways; row `spill_uniform`).  Blocks with a closed spillway are left
out.  Chronological stages keep one independent spill per block, and so
does a reservoir with `daily_cycle` (hours of a typical day) or `cycle_window`,
a regulation pond of any cycle, and a reservoir whose usable volume
$`\overline{V} - \underline{V}`$ cannot absorb the change of its fixed inflow
between blocks.  With $`C_b`$, $`T_b`$ the inflow volume and hours up to block
$`b`$ (own inflows and those of the junctions upstream, up to the next
reservoir), one spill flow is used when, in every scenario,

```math
\overline{V} - \underline{V} \ge \max\Bigl\{
  \max_b \bigl(w^{+} T_b - C_b\bigr),\;
  \max_b \bigl(C_b - w^{-} T_b\bigr) \Bigr\},
\qquad w^{+} = \max_b \frac{C_b}{T_b},\; w^{-} = \min_b \frac{C_b}{T_b}
```

which is 0 for a constant inflow;
`uniform` / `free` force either form on every stage.  The overflow spill
modes below are laws of each block and keep the drain per block.
<!-- source: source/spill_om_cost.cpp (add_uniform_spill) -->

#### Volume Cap Margin (`storage_cap_margin`)

A storage that starts a stage at its cap has two valid values of the start
volume: one unit more must be thrown away in the first block, one unit less
costs nothing.  With `model_options.storage_cap_margin` $`\varepsilon`$ > 0
the blocks before the last one use a slightly higher cap:

```math
v_{r,b} \le \overline{V}_{r,b} + \min(\varepsilon,\, 10^{-3}\,\overline{V}_{r,b})
  \qquad b \ne b_{\text{last}}
```

The stage-end cap stays exact.  A water right without savings only falls
inside the stage, so its last block takes the margin as well.

<!-- source: include/gtopt/storage_lp.hpp (storage_cap_with_margin) -->

#### Overflow-Only Spill (`spill_mode`)

By default (`spill_mode = "free"`) the spill column is a controlled outlet
usable at any level, up to `spillway_capacity`.  An uncontrolled overflow
spillway obeys instead the law

```math
\text{spill}_{r,s,t,b} > 0 \;\Rightarrow\; v_{r,s,t,b} = C_{r,t,b},
```

with $`C_{r,t,b} = \min(\text{crest}_r, \overline{V}_{r,t,b})`$ (`spill_crest`) the
crest (default `emax`; PLP: `VolReb` of `plpvrebemb.dat`).

**No LP encodes this law exactly without an objective term.**  Take a block
with fixed start volume, inflow and a turbine flow $q$: the schedules
$(q = 0,\ v = C,\ \text{spill} = 1)$ (one unit of overflow) and
$(q = 2,\ v = C - 1,\ \text{spill} = 0)$ both obey the law; their midpoint
$(q = 1,\ v = C - \tfrac12,\ \text{spill} = \tfrac12)$ spills below the
crest.  Any convex (LP) feasible set containing both contains the midpoint,
so without a cost (or binaries) some voluntary spill below the crest stays
feasible.  PLP's `vrbp - vrbn = V - VolReb`,
$`\text{qrb}\,\Delta \le \text{vrbp}`$ (`genpdreb.f`) is not exact either: `vrbn` is free and
uncosted, so `vrbp` can be inflated; PLP relies on the Costo de Rebalse on
`qrb`.  gtopt offers, with **no cost on the spill**:

- `overflow` — the tightest LP.  With $`L_{r,t,b}`$ the lower bound of
  $`v_{r,s,t,b}`$ and $`Q_r`$ the spillway capacity:

  ```math
  v_{r,s,t,b} \le C_{r,t,b}, \qquad
  \text{spill}_{r,s,t,b}\,(C_{r,t,b} - L_{r,t,b})
  \;\le\; Q_r\,(v_{r,s,t,b} - L_{r,t,b})
  ```

  This is the convex hull of the overflow law over $`v \in [L, C]`$
  (the disjunction "$`\text{spill} = 0,\ v \in [L, C]`$" or
  "$`v = C,\ \text{spill} \in [0, Q]`$"): every physical overflow stays
  feasible (at the crest the full capacity is available) and the spill
  vanishes linearly toward the floor.
- `overflow_mip` — exact, one binary $`y_{r,s,t,b}`$ per block:
  $`\text{spill} \le Q_r\, y`$, $`v \ge L + (C - L)\, y`$.  Projecting
  $y \in [0, 1]$ out of its LP relaxation gives exactly the `overflow`
  hull, so `overflow` is the ideal LP formulation of the law.  For
  monolithic / unit-commitment runs, not SDDP phases.

**Inflow cap (both overflow modes).**  A valid inequality the hull with a
fixed $Q_r$ does not imply: spill at the crest never exceeds the water
arriving at the reservoir junction $j$ in the block,

```math
\text{spill}_{r,s,t,b} \;\le\; \sum_{k \in \text{in}(j)} x_{k,s,t,b}
```

where $`\text{in}(j)`$ are the positive terms of the junction balance
other than the reservoir's own extraction (natural inflows, incoming
waterways, upstream spill routed to $`j`$).  A fixed natural inflow that
`lp_reduction` substitutes into the balance right-hand side enters the row
as the constant it is.  Proof: the junction balance is

```math
\textstyle\sum_\text{in} + \text{ext}_b - \sum_\text{out} = 0
```

and the storage balance is

```math
v_b = a\,v_{b-1} - \phi\,\Delta_b\,(\text{ext}_b + \text{spill}_b) - \ldots
```

($`a \le 1`$, the omitted terms are losses).  A block that spills ends at
$`v_b = C_b`$; if $`v_{b-1} \le C_b`$ then
$`\phi\,\Delta_b\,(\text{ext}_b + \text{spill}_b) \le 0`$, so

```math
\text{spill}_b \le -\text{ext}_b = \textstyle\sum_\text{in} - \sum_\text{out} \le \sum_\text{in}
```

A block that does not spill satisfies the row because the inflows are
non-negative.  The row is therefore emitted only when every other balance
term has a non-negative lower bound and the previous storage column is
bounded by the crest ($`\overline{v}_{b-1} \le C_b`$); it is added after
the whole cell is assembled (it needs every balance term).  With no inflow
it forbids any spill below the crest, exactly as the MIP does.
<!-- source: source/reservoir_lp.cpp (ReservoirLP::add_overflow_inflow_cap) -->

**When the LP is exact anyway (dominance).**  Inside the hull a
voluntary spill below the crest is never strictly profitable when the
spilled water is worth no more than the retained water: (i) a spill to a
sink (no `spill_junction`, the plp2gtopt default) loses the water, while
retaining it keeps an option of non-negative value (future cost
non-increasing in storage, `ecost` $\le 0$), and a later overflow, if
any, happens at the crest where the hull allows it; (ii) a routed spill
reaching the same junction as a turbine with spare capacity is dominated
by turbining (same water downstream plus energy at a non-negative
price).  The remaining case — a routed spill past a binding outlet cap —
is the "Ralco bypass"; it is closed structurally by capping the net
drawdown (`ReservoirDischargeLimit.applies_to = "net_drawdown"`, §5.10
ter), which counts the spill.  At a full reservoir, spill and turbine tie
only if the turbined energy is worth zero; the tie changes neither the
cost nor the duals.
<!-- source: source/reservoir_lp.cpp (ReservoirLP::add_overflow_spill) -->

**Spill only at vmax by topology, not by price (plp2gtopt default since
2026-12-23).**  A large reservoir spills only when it is full; a spill
with $`v < \overline{V}`$ is a fictitious artefact.  No "spill only at
$`v = \overline{V}`$" row is needed (it would be the complementarity
$`\text{spill}_b \, (\overline{V} - v_b) = 0`$, i.e. the MIP above):
plp2gtopt routes the spill of **every** reservoir to the sink (no
`spill_junction`; `--spill-downstream` empty), so case (i) holds for all
of them — the spilled water leaves the generating chain and is not
turbinable downstream, so with a non-negative future value of storage a
spill below vmax never lowers the cost.  The spill column keeps only the
gates' O&M tie-break ($`c_r^{\text{om}} = 0.1`$ \$/hm³ from plp2gtopt,
energy equivalent $`\le 0.01`$ \$/MWh); the spill cost is never raised
to the water value to block the spill (that only produces negative
prices).  The cases left are those where the stored water is worthless at
the margin: a fixed end volume (forced outflow), an end-of-horizon with no
future value, or every outlet at its cap.  The post-check
`gtopt_check_output` `spill_below_vmax` reports, for each reservoir with
a scalar $`\overline{V} \ge 50`$ hm³, the blocks with
$`\text{spill}_b > 10^{-3}`$ m³/s and
$`v_b < \overline{V}^{\text{eff}} - \max(10^{-2}, 10^{-4}\overline{V})`$ hm³.
The spill counts every spill-like outflow (the drain column, the drain of
the reservoir's junction, the `_ver_` / `Vert_` / `type = "spill"`
waterways leaving it).  $`\overline{V}^{\text{eff}}`$ is
$`\overline{V}`$ lowered to the volume where a seepage curve reaches the
outlet capacity of its receiving junction (CIPRESES: 20.1 m³/s into Ojos
de Agua caps the storage at 175.85 hm³ < 176.91 hm³, as in PLP).  The
blocks of a stage are load-duration blocks, not a time sequence, so a
stage that overflows may book all its spill in one block, dip and refill:
a hit with a full block later in the same stage is an *intra-stage spill
pulse*; a hit with no full block from it to the stage end is a
*fictitious spill*.  Both are reported separately.
`--legacy-profile cen` restores the pre-2026-12-23 routing of the CEN
head ponds (Pehuenche, Pangue, Pilmaiquén, Cipreses to their PLP
`ser_ver` junction), where case (ii) applies instead.
<!-- source: scripts/plp2gtopt/junction_writer.py (_spill_routed_downstream); scripts/gtopt_check_output/_spill_below_vmax.py -->

#### Volume Bounds

```math
\underline{V}_{r,t} \;\leq\; v_{r,s,t,b} \;\leq\; \overline{V}_{r,t}
\qquad \forall \; r, s, t, b
```

with initial volume $v_{r,s,t_0,b_0} = V_r^0$ and optional final volume
target.

<a id="emin-ramp-from-eini"></a>

#### emin Ramp from eini (`emin_ramp`)

Under `model_options.strict_storage_emin = true` the floor
$\underline{V}\_{r,t,b}$ (`emin`) is a hard lower bound of every volume
column, the stage-start (`sini`) and stage-end handoff included.  A
reservoir that starts below it, $V_r^0 < \underline{V}\_{r,t_0,b_0}$, is
infeasible in the first blocks.  With `Reservoir.emin_ramp = "from_eini"`
(or the default `model_options.emin_ramp`) the floor becomes the
**deliverable** level, rising from $V_r^0$:

```math
\underline{V}^{\text{ramp}}_{r,t,b} = \max\bigl(0,\ \min(\underline{V}_{r,t,b},\ L_{r,k})\bigr),
\qquad L_{r,k} = L_{r,k-1} + \Delta L_{r,k}(L_{r,k-1}),\quad L_{r,-1} = V_r^0
```

over the reservoir's blocks $k = (t, b)$ in time order from the first
stage it is active in.  The ramp ends at the first block with
$L_{r,k} \ge \underline{V}\_{r,k}$; from there on the floor is
`emin` again.  The stage-start column gets
$\min(\underline{V}\_{r,t,b_0}, L_{r,k_0-1})$, the level at the end of
the previous block.  Two growth modes (`emin_ramp_mode`):

- `rate`: $\Delta L_{r,k} = \rho_r \Delta_k$ with
  $\rho_r$ = `emin_ramp_rate` [hm³/h] (default mode when the rate is
  set).
- `inflow`:

  ```math
  \Delta L_{r,k} = \alpha_r \Delta_k \Bigl(\min_{\omega} \sum_{f \in \mathcal{F}(j_r)} \pm q_{f,\omega,k} - \sum_{w \in \mathcal{W}^{\text{out}}(j_r)} \underline{f}_{w,k} - \sum_{\sigma} \max\bigl(\underline{f}_{w_\sigma,k}, \overline{\phi}_{\sigma}(L_{r,k-1})\bigr)\Bigr)
  ```

  the minimum over **all** scenarios $\omega$ of the simulation (aperture
  sources included) of the exogenous `Flow` inflow at the reservoir
  junction $j_r$, minus the mandatory outflows — the `fmin` of the
  waterways leaving $j_r$ and the seepage $\sigma$ of the reservoir at the
  ramp level (largest seepage line).  Upstream releases are decisions and
  are not counted, so the floor is conservative; a priced `Flow` (`fcost`,
  the band $`0 \le q_f \le \mu_f`$) is a decision too and is not counted
  either.

No column, row or penalty is added: only the lower bounds change, so the
LP size equals the lax (`strict_storage_emin = false`) LP and no soft
`emin` or fictitious inflow enters the objective.  With `eini` ≥ `emin` the
ramp is a no-op; `strict_storage_emin = false` makes it irrelevant (the
floor is 0 there).

**SDDP non-anticipativity.**  The schedule $L_{r,k}$ is evaluated once
from the **case** initial volume $V_r^0$ (the `eini` of the first stage),
never from a phase's trial state `sini`, and its inputs are
scenario-independent (`rate`, or the minimum over all scenarios in
`inflow` mode).  Every (scene, phase) LP therefore carries the identical
floor in every iteration: the bound is input data, not a state-dependent
constraint, and the Benders cuts stay valid.  A per-scenario inflow ramp
would be anticipative (the floor of stage $t$ would read the scenario's
future inflows) and a state-dependent ramp from `sini` would make the
feasible set a function of the trial point; both are excluded by
construction.  Since the `inflow` floor is reachable with zero release in
the driest hydrology of the set, it is deliverable in every forward
scenario and every aperture drawn from it; an aperture hydrology outside
the scenario set may be drier (then the elastic filter handles it as for
any hard bound).

`validate_planning` warns when `strict_storage_emin` is on, `eini` is
below an inline `emin` and no ramp is set; the LP build logs, once per
reservoir, the block where the ramp reaches `emin` (or a warning when it
never does within the horizon).  Case:
[`cases/emin_ramp_hydro_thermal`](../../cases/emin_ramp_hydro_thermal/README.md).
<!-- source: include/gtopt/emin_ramp.hpp, source/reservoir_lp.cpp
(ReservoirLP::make_emin_ramp_schedule), include/gtopt/storage_lp.hpp
(StorageOptions::emin_ramp_caps) -->

#### Turbine Power Conversion

Each turbine $u$ links a water-source flow column $q_{u,s,t,b}$ to a
generator $g$ via a water-to-power conversion:

```math
p_{g,s,t,b} = \kappa_u \cdot q_{u,s,t,b}
\qquad \forall \; u, s, t, b
```

or, when the turbine allows partial water bypass (drain mode):

```math
p_{g,s,t,b} \;\leq\; \kappa_u \cdot q_{u,s,t,b}
\qquad \forall \; u, s, t, b
```

The flow source $q_{u,s,t,b}$ depends on the turbine's connection mode:

- `flow` mode (highest priority): $q_{u,s,t,b} = Q_{f,s,t,b}$ where $f$
  is the referenced `Flow` element's fixed schedule.
- **built-in waterway** mode (`junction_a` set):
  $q_{u,s,t,b} = \tilde{\varphi}_{u,s,t,b}$, the turbine's own per-block
  flow column.  This column enters the upstream junction's balance as
  an outflow and (when `junction_b` is set) the downstream junction as
  an inflow — see the Junction Water Balance above.
- `waterway` mode (legacy): $q_{u,s,t,b} = \varphi_{w,s,t,b}$ where $w$
  is the referenced `Waterway`.

With `capacity` $`\overline{Q}_{u,t}`$ set, the turbined flow is capped,
$`q_{u,s,t,b} \le \overline{Q}_{u,t}`$.  In the built-in waterway mode this
is the column's upper bound; in `waterway` mode it is a per-block
`capacity` row (dual: `Turbine/capacity_dual`), or, under
`model_options.lp_reduction`, the tightened upper bound
$`\min(\overline{\varphi}_w, \overline{Q}_{u,t})`$ of the waterway
column (same feasible set and optimum; the shadow price is then the
column's reduced cost and no `capacity_dual` is written).

In `flow` mode the right-hand side is the constant
$`\kappa_u Q_{f,s,t,b}`$.  Under `lp_reduction` (monolithic method, no
`fcost`, no inflow model and no head curve on the turbine) neither the flow
column nor the conversion row is built: the constant is an upper bound of
the generation column, and `conversion_dual` is recovered from its reduced
cost as for the generator profile rows.  `Flow/flow_sol` still carries the
discharge.

Fail-closed (§5.8): when the turbine is inactive, its junction is
inactive, or the flow / waterway column $q_{u,s,t,b}$ does not exist
(inactive, no data, or elided at $\underline{\varphi} = \bar\varphi = 0$),
the generation $p_{g,s,t,b}$ is closed ($\le 0$), never left free.
Conversely, when the generator column is elided ($\bar p = 0$ under
`lp_reduction`) the `waterway`-mode turbine emits no conversion row and
instead pins the waterway column to $`q_{u,s,t,b} = 0`$, the value the
row would force.  A positive waterway minimum flow
$`\underline{\varphi}_w > 0`$ makes the un-reduced LP infeasible there, so
the reduced build rejects it with an error naming the waterway `fmin`
instead of dropping it (a `drain` turbine keeps its column bounds).

##### Volume-Dependent Efficiency

In practice, the conversion rate $\kappa_u$ is not constant — it depends
on the hydraulic head, which is a function of the reservoir volume.  When
a `ReservoirProductionFactor` element is defined for a turbine, the solver
replaces the static $\kappa_u$ with a volume-dependent function.

The efficiency is modelled as a **concave piecewise-linear envelope**
parameterised by $N$ segments:

$$
\kappa_u(v) = \min_{i=1}^{N} \lbrace c_i + m_i \cdot (v - v_i) \rbrace
$$

where for each segment $i$:

| Symbol | JSON field  | Meaning |
|--------|-----------|---------|
| $v_i$  | `volume`  | Volume breakpoint [hm³] |
| $m_i$  | `slope`   | Marginal efficiency change per hm³ |
| $c_i$  | `constant`| Efficiency intercept at breakpoint $v_i$ |

The result is clamped to zero: $\kappa_u(v) \ge 0$.  The fallback
`mean_production_factor` $\bar{\kappa}_u$ is used when the solver cannot modify
LP matrix coefficients in-place.

**How $\kappa_u(v)$ enters the LP** (`model_options.production_factor_mode`).
The linearisation point is $V_0 = \tfrac12(v^{\text{ini}} + v^{\text{fin}})$
of the last solve (the propagated start volume and the stage's last solved
end volume; the case `eini` before any solve), refreshed by `update_lp`
between SDDP iterations / phases.  At build time the first stage of the
horizon uses $V_0 = v^{\text{ini}}$ (known data, as PLP does) and the later
stages the turbine's `production_factor`.  Monolithic runs build the LP
once and never call `update_lp`.  Without `segments` there is no curve and
the turbine's `production_factor` stays.

*`fixed`.*  $\kappa_u$ is the turbine's `production_factor`; the curve is
not used (PLP's optional averages mode, `PLP_RENDPROM_MODE=si`).

*`iterative` (default).*  The coefficient is set to $\kappa_u(V_0)$
(`set_coeff(row, col, -η·κ_u(V_0))`).  Inside one LP the factor is a
constant, so stored water has no head value: two trial states that differ
only in volume have the same generation per m³/s.

*`stage_start`.*  As `iterative` with $V_0 = v^{\text{ini}}$, the volume the
stage starts with in the current pass.  This is PLP's rule (`plp-rendim.f`);
`plp2gtopt --legacy-profile cen` selects it.

*`taylor`.*  The bilinear $`p = \eta\,\kappa_u(v)\,q`$ is replaced by its
first-order Taylor plane at the operating point $(V_0, q_0)$, $q_0$ the
block's turbine flow of the last optimal solve (0 before the first solve):

```math
p_{g,s,t,b} \;\le\; \eta\,\kappa_u(V_0)\, q_{u,s,t,b}
 + \eta\,\kappa_u'(V_0)\, q^{0}_{u,s,t,b}
   \Bigl(\tfrac12\bigl(v^{\text{ini}}_{r,s,t} + v^{\text{fin}}_{r,s,t}\bigr) - V_0\Bigr)
```

```math
p_{g,s,t,b} \;\le\; \eta\,\kappa^{\max}_u\, q_{u,s,t,b}
```

$\kappa_u'(V_0)$ is the slope of the active segment (the smaller one at a
kink, the conservative super-gradient; 0 where $\kappa_u$ is clamped to
0).  The plane is written into the existing conversion row on the
reservoir's own $v^{\text{ini}}$ / $v^{\text{fin}}$ columns, so stored
water gets the marginal head value $`\eta\,\kappa_u'(V_0)\,q^0`$ per hm³
(half on each column).  $V = \tfrac12(v^{\text{ini}}+v^{\text{fin}})$ is
the volume the iterative mode evaluates, so at $V = V_0$ the plane is the
iterative row; in SDDP the $v^{\text{ini}}$ of a phase's first stage is the
incoming-state column, so the head term is part of its reduced cost and
of the Benders cut coefficient with no special case (the LP stays linear
in the state, so the cuts are valid for the LP it is solved with; like
the iterative mode, the plane moves between iterations).

$p = \kappa(v) q$ is not concave, so the plane is exact only along the
two axes through $(V_0, q_0)$: it over-estimates for $(v > V_0, q < q_0)$
and $(v < V_0, q > q_0)$ and under-estimates in the other two quadrants.
Two guards follow: the row becomes $\le$ (an equality would pin $v$ to
$V_0$ in blocks with $q = 0$, and $p \ge 0$ forces
$`\kappa(V_0)\,q \ge \kappa'(V_0)\,q_0\,(V_0 - v)`$, a flow of at most the
relative head loss times $q_0$), and the guard row caps the power at the
curve's largest value $\kappa^{\max}_u$ on the $v^{\text{fin}}$ column
bounds (or the build-time rate when larger), so the plane never yields
power without water.  The concave envelope of the neighbouring segments is
not added: `update_lp` re-selects the active segment at every refresh.

`fixed` and `taylor` are opt-in; with `taylor` the head value removes the
degenerate tie between "spill now" and "keep the water" that the
iterative coefficient leaves when the only difference is the head.

*SDDP caveat.*  Each cut is exact for the plane it was built with, but
cuts of earlier iterations stay in the LP after the plane has moved.
Because the `taylor` plane also moves the state coefficient (the
$v^{\text{ini}}$ term), the earlier cuts go stale faster than with
`iterative`, where only the flow coefficient changes.  Stale cuts can
push LB above UB and bias the policy.

On the Orero–Irving 4-reservoir, 24 h cascade (pf(V)·q refit, no travel
delays), the true cost of each schedule compares as follows (USD):

| Method                        | True cost | vs NLP optimum |
|-------------------------------|----------:|---------------:|
| exact NLP optimum             |   912,534 |              — |
| successive LP, `taylor` planes|   912,611 |         +0.01% |
| SDDP `iterative`              |   918,937 |         +0.70% |
| SDDP `taylor`                 |   926,149 |         +1.49% |

The successive LP re-solves the whole horizon with no cuts.  So the plane
itself is accurate; the SDDP loss comes from stale cuts, not from the
linearisation.

#### Filtration (Water Seepage)

Filtration models the seepage flow $\varphi$ of reservoir $r$ through
waterway $w$ as a function of the reservoir's end-of-stage volume:

```math
\varphi_{i,s,t,b} = a_i + b_i \cdot v^{\text{fin}}_{r,s,t}
\qquad \forall \; i, s, t, b
```

where $a_i$ is the constant term (RHS) and $b_i$ is the slope (seepage rate
per unit volume).

**Piecewise-linear filtration (plpfilemb.dat / plpcenfi.dat segments).**
A set of segments $\lbrace(V_k, b_k, c_k)\rbrace_{k=1}^{K}$ defines the lines
$\ell_k(V) = c_k + b_k \cdot V$ ($c_k$ is the intercept at $V = 0$; PLP
`Constante`).  `model_options.seepage_mode` selects how they enter the LP.

*`max_of_lines`.*  The curve is evaluated at the end-of-stage
volume as the upper envelope of the lines, one row per segment and block:

```math
\varphi_{i,s,t,b} \;\ge\; c_k + b_k \cdot v^{\text{fin}}_{r,s,t}
\qquad \forall\, k,\; \forall\, b,
\qquad \varphi_{i,s,t,b} \ge \underline{\varphi}_i \;(= 0)
```

so $\varphi \ge M(v^{\text{fin}}) := \max\lbrace 0, \max_k \ell_k(v^{\text{fin}})\rbrace$.
$M$ is convex, so it lies below its chord over the stage's volume range
$[\underline{v}, \overline{v}]$ (the efin column bounds), which caps the
flow from above:

```math
\varphi_{i,s,t,b} \;\le\; M(\underline{v}) +
\frac{M(\overline{v}) - M(\underline{v})}{\overline{v} - \underline{v}}
\,\bigl(v^{\text{fin}}_{r,s,t} - \underline{v}\bigr)
```

The seepage outlet usually feeds a downstream plant, so the seepage water
is not lost: without the cap the `>=` rows let the model use the outlet
as a bypass up to its `fmax` whenever the water is worth more downstream
(seen on real PLP bases: hundreds of m³/s through a seepage outlet).  With
it, $M(v^{\text{fin}}) \le \varphi \le$ chord, and when the reservoir water
has value the optimum takes $\varphi = M(v^{\text{fin}})$; for a convex PLP
curve (the usual case) $M$ is the curve itself, and near a break-point
where two lines cross it takes the larger one.  No line imposes a volume floor: below a line's zero
crossing the row is slack and $\varphi$ follows the next line or 0.  The
rows do not depend on the trial state, so `update_lp` does nothing and the
Benders cuts of SDDP see a fixed LP.  When the water is worth more downstream
$\varphi$ may sit above $M$ (at most up to the chord); `gtopt_check_output`
(`seepage_floor`) reports those stages.  The reported `seepage` dual is the sum of the
per-segment row duals of the block.

*`convex_hull` (default).*  Let
$`C(v) = \max\lbrace \underline{\varphi}_i, c_{k(v)} + b_{k(v)} v\rbrace`$
be the curve itself (segment $`k(v)`$ selected at $`v`$, clipped at the
waterway's `fmin`) on the efin range $`[\underline{v}, \overline{v}]`$.
The tightest linear description of its graph is the convex hull
$`\mathcal{H} = \operatorname{conv}\lbrace (v, C(v)) \rbrace`$ over that
range; since $`C`$ is piecewise linear, $`\mathcal{H}`$ is the polygon
spanned by the piece end-points (computed by a monotone chain), bounded by
lower lines $`L_j`$ and upper lines $`U_j`$:

```math
\varphi_{i,s,t,b} \;\ge\; L_j(v^{\text{fin}}_{r,s,t})\ \ \forall j,
\qquad
\varphi_{i,s,t,b} \;\le\; U_j(v^{\text{fin}}_{r,s,t})\ \ \forall j .
```

For a convex $`C`$ this is $`C \le \varphi \le`$ chord (the `max_of_lines`
rows); for a concave $`C`$ it is chord $`\le \varphi \le C`$; for a linear
$`C`$ it is $`\varphi = C`$.  A solution leaves the curve by at most the
hull gaps
$`\Delta^{+} = \max_v (\min_j U_j(v) - C(v))`$
(fictitious seepage, when the water is worth more downstream) and
$`\Delta^{-} = \max_v (C(v) - \max_j L_j(v))`$
(hidden seepage, when the water has value), attained at piece end-points
and logged once per element at build.  CEN CIPRESES (4.72 to 176.9 hm³,
concave at 70 hm³, convex at 98 hm³): $`\Delta^{+} = 1.20`$ m³/s at
98 hm³, $`\Delta^{-} = 5.83`$ m³/s at 70 hm³.
Slopes and constants below the roundoff of the curve
($`10^3\,\varepsilon`$ times its largest flow term, at least 1 m³/s) are
written as 0, in every seepage mode.
The rows are fixed, so SDDP cuts stay valid.

*`exact_mip`.*  The hull rows plus one binary $`z_p`$ per piece
$`p = [v_p^0, v_p^1]`$, $`\ell_p(v) = c_p + b_p v`$, of $`C`$:

```math
\sum_p z_p = 1, \qquad
\sum_p v_p^0 z_p \;\le\; v^{\text{fin}}_{r,s,t} \;\le\; \sum_p v_p^1 z_p,
```
```math
-M_p^{-}(1 - z_p) \;\le\; \varphi_{i,s,t,b} - \ell_p(v^{\text{fin}}_{r,s,t})
\;\le\; M_p^{+}(1 - z_p)\quad \forall p, b,
```

with $`M_p^{+} = \max_v (C(v) - \ell_p(v))^{+}`$ and
$`M_p^{-} = \max_v (\ell_p(v) - C(v))^{+}`$ over the range (finite,
attained at piece end-points).  Hence $`\varphi = C(v^{\text{fin}})`$ exactly, for any shape of
$`C`$.  A MIP: `method = monolithic` only (validation error otherwise); a
continuous (relaxed) phase leaves the binaries continuous and the hull rows
keep the relaxation tight.

*`segment_at_start` (PLP).*  The segment $k^{\ast}$ with the largest breakpoint
$V_{k^*} \le V^{\text{ini}}$ (start-of-stage volume, PLP `FFiltracionesi`) is
frozen for the stage and one equality row per block is written:

```math
\varphi_{i,s,t,b} = c_{k^{\ast}} + b_{k^*} \cdot v^{\text{fin}}_{r,s,t}
```

`update_lp` re-selects $k^{\ast}$ from the propagated $V^{\text{ini}}$ between
phases (always re-issuing the coefficient and the right-hand side).  With
$\varphi \ge 0$ a negative $c_{k^{\ast}}$ is a per-stage floor
$v^{\text{fin}} \ge -c_{k^{\ast}}/b_{k^*}$, which can sit far above `emin`
(Colbún: 460 / 660.3 / 666.2 hm³ against emin 381.6 hm³).
*`segment_at_start_hull`.*  The equality above on the first stage of each
phase (where $V^{\text{ini}}$ is data or the previous phase's solved
$v^{\text{fin}}$), the `convex_hull` rows on the later stages of the phase,
whose $V^{\text{ini}}$ is a column of the same LP (plain `segment_at_start`
takes the segment of the case `eini` for those stages).
This is analogous to the piecewise-linear efficiency update for turbines
(§5.10).

The PLP input for this model is `plpfilemb.dat`, parsed by `FilembParser` in
`scripts/plp2gtopt/filemb_parser.py`.  Volume breakpoints are in hm³ and
slopes in m³/s per hm³, the units of gtopt reservoir volumes; PLP's Mm³
is the same unit, so no conversion is applied.  Constants are in m³/s.  The legacy `plpcenfi.dat` file is also supported via
`CenfiParser`; `plpfilemb.dat` takes precedence when both are present.

### 5.10 bis Hydro Pump

A `Pump` element $h \in \mathcal{H}$ couples a waterway flow variable
$\varphi_{w,s,t,b}$ [m³/s] to the served load of a demand
$\ell_{d,s,t,b}$ [MW] representing the pump motor. Physically, the pump
must consume at least $\phi_h / \eta_h$ MW of electrical energy per m³/s
of water raised, where $\phi_h$ is the nominal pump factor and
$\eta_h \in (0,1]$ is the stage efficiency.

#### Conversion Constraint

```math
\begin{aligned}
\frac{\phi_{h,t}}{\eta_{h,t}} \; \varphi_{w,s,t,b} \;-\; \ell_{d,s,t,b} \;\leq\; 0
\qquad \forall \; h \in \mathcal{H},\; s,t,b
\end{aligned}
```
<!-- source: source/pump_lp.cpp:86-97 -->

Equivalently, $`\ell_{d,s,t,b} \geq (\phi_{h,t}/\eta_{h,t})\,\varphi_{w,s,t,b}`$:
the optimizer must supply enough electrical power through demand $d$ to
sustain the water flow pumped through waterway $w$.

Fail-closed (§5.8): when the pump is inactive, or the pump load
$\ell_{d,s,t,b}$ has no column (demand inactive or `lmax` = 0), the
pumping direction of the waterway is closed, $\varphi_{w,s,t,b} \le 0$
(a negative `fmin` is kept), instead of dropping the conversion row
(which lifted water for free).

#### Waterway Capacity (Optional)

When a pump capacity $\overline{Q}_{h,t}$ is specified for the stage, an
additional per-block cap is added on the waterway flow:

```math
\begin{aligned}
\varphi_{w,s,t,b} \;\leq\; \overline{Q}_{h,t}
\qquad \forall \; h \in \mathcal{H},\; s,t,b
\end{aligned}
```
<!-- source: source/pump_lp.cpp:99-112 -->

Under `model_options.lp_reduction` the row is replaced by the tightened
upper bound $`\min(\overline{\varphi}_w, \overline{Q}_{h,t})`$ of the
waterway column, as for the turbine capacity (same feasible set and
optimum; no `capacity_dual` output).

The waterway and demand referenced by the pump retain their native
contributions to the junction water balance (§5.10) and the bus power
balance (§5.1) respectively; the pump element adds only the coupling row
(and the optional capacity row).

### 5.10 ter Reservoir Discharge Limit

A `ReservoirDischargeLimit` element $\ell \in \mathcal{DL}$ imposes a
**volume-dependent cap** on the discharge of every block, selected from
a piecewise-linear envelope indexed by the reservoir volume.  It is a
peak-flow limit (a penstock or a safety limit), so it binds each block,
not the stage average.  Exactly one of `waterway` / `turbine` must be
set on the element:

- `waterway`-referenced: the cap binds a classic `Waterway`'s flow
  column $\varphi_{w,s,t,b}$.
- `turbine`-referenced: the cap binds a built-in waterway turbine's
  own flow column $\tilde{\varphi}_{u,s,t,b}$ (the LP picks the
  source via `ReservoirDischargeLimitLP::uses_turbine()`); a block
  whose turbine flow column is elided gets no row.

`applies_to` selects what is capped: `turbine` (default, the rows below),
`net_drawdown` or `net_rise`.

#### Net-Drawdown Cap (`applies_to = "net_drawdown"`)

PLP's Ralco constraint (`genpdralco.f`) caps the stage-average reservoir
flow `qe`, i.e. the net storage drawdown, not the turbine flow.  With the
balance $`v_b = v_{b-1} - \alpha_r (d_b + \text{spill}_b)\,\Delta_b`$, one
stage row

```math
\sum_{b \in \mathcal{B}_t} \frac{\Delta_b}{\sum_{b'} \Delta_{b'}}
\bigl(d_{r,s,t,b} + \text{spill}_{r,s,t,b}\bigr)
\;-\; m_{k^*}^\ell\, v^{\text{fin}}_{r,s,t} \;\leq\; c_{k^*}^\ell
```

caps turbine + spill + every other release net of the arrivals: spill can
no longer bypass the cap, and with a turbine of spare capacity the LP
prefers turbining (dominance).  No `waterway` / `turbine` reference is
needed.  The row is stored under the stage's first block, so the segment
update below patches it like a block row.
<!-- source: source/reservoir_discharge_limit_lp.cpp (net_drawdown) -->

#### Daily Cap (`period = "day"`)

The cap holds for the mean flow of each day.  Let $\mathcal{W}_t$ be the
days of the stage: the calendar days of a chronological stage, the days
of a typical period, or the whole stage when its blocks are load blocks.
One row per day $w \in \mathcal{W}_t$ replaces the rows of `applies_to`:

```math
\sum_{b \in w} \frac{\Delta_b}{\sum_{b' \in w} \Delta_{b'}}\, q_{\ell,s,t,b}
\;-\; m_{k^*}^\ell\, v_{r,s,t,w} \;\leq\; c_{k^*}^\ell
```

with $q$ the flow of the waterway or turbine, or
$`d_r + \text{spill}_r`$ with `net_drawdown`, and $`v_{r,s,t,w}`$ the
volume at the end of day $w$ on a chronological stage and
$`v^{\text{fin}}_{r,s,t}`$ otherwise.  The segment is one for the whole
stage.
<!-- source: source/reservoir_discharge_limit_lp.cpp (period = day),
include/gtopt/day_windows.hpp -->

#### Rate of Change of the Volume (`period = "block"`, `net_rise`)

`net_rise` caps the net flow with its sign changed,
$`q = -(d_r + \text{spill}_r)`$, and `period = "block"` makes every block
its own $w$.  A limit $`R^{\downarrow}`$, $`R^{\uparrow}`$ [hm³/h] on the
fall and the rise of the volume is then

```math
-\frac{R^{\uparrow}}{\alpha_r} \;\le\; d_{r,s,t,b} + \text{spill}_{r,s,t,b}
\;\le\; \frac{R^{\downarrow}}{\alpha_r}
```

which by the volume balance is
$`-R^{\downarrow}\Delta_b \le v_b - v_{b-1} \le R^{\uparrow}\Delta_b`$
without losses.  The row has no volume of the block before it, so it is
valid when the blocks have no order (load blocks), on a typical period
that repeats, and at the first block of an SDDP phase.  With
`net_rise` and `period = "stage"` the row is on the stage mean.
<!-- source: source/reservoir_discharge_limit_lp.cpp (net_rise, windows) -->

#### Volume-Dependent Cap

Given piecewise segments $`\lbrace(V_k^\ell, m_k^\ell, c_k^\ell)\rbrace_{k=1}^{K}`$
(`volume` [hm³], `slope` [m³/s per hm³], `intercept` [m³/s]), the
active segment $k^\*$ yields slope $`m_{k^*}^\ell`$ and intercept
$`c_{k^*}^\ell`$.  One row per block anchors the cap on the
end-of-stage volume $`v^{\text{fin}}_{r,s,t}`$ (`efin`) of the
associated reservoir $r$:

```math
\varphi_{w,s,t,b} \;-\; m_{k^*}^\ell\, v^{\text{fin}}_{r,s,t} \;\leq\; c_{k^*}^\ell
\qquad \forall \; \ell,\; s,t,\; b \in \mathcal{B}_t
```
<!-- source: source/reservoir_discharge_limit_lp.cpp (per-block rows) -->

The start-of-stage volume `eini` has no coefficient, which keeps the row
feasible at `efin = emin` whenever $`c_k^\ell + m_k^\ell\, \underline{V}_r \ge 0`$
(checked when the planning is validated).  The segment is selected
outside the LP: at build time by the reservoir's initial volume, and
between SDDP iterations by the average volume
$`(v^{\text{ini}} + v^{\text{fin}})/2`$ of the previous solve; the
solver then patches the `efin` coefficient ($`-m_{k^*}^\ell`$) and the
right-hand side ($`c_{k^*}^\ell`$) in place.
<!-- source: source/reservoir_discharge_limit_lp.cpp (update_lp) -->

### 5.11 Capacity Expansion Constraints

Capacity expansion applies uniformly to generators, demands, lines,
batteries, and converters. The modular expansion structure follows the
standard GTEP approach [[1]](#ref1) [[2]](#ref2) [[3]](#ref3) [[10]](#ref10).
For each expandable component $g$ at stage $t$:

#### Installation Balance

```math
\bar{C}_{g,t} - C_{g,t} = (1 - \xi_{g,t}) \cdot
\bigl(\bar{C}_{g,t-1} - C_{g,t-1}\bigr)
\;+\; M_g \cdot m_{g,t}
```

```math
\xi_{g,t} = 1 - (1 - r_{g,t})^{(\tau_t - \tau_{t-1})/8760}
```
<!-- source: source/capacity_object_lp.cpp (add_to_lp) -->

where:
- $\bar{C}_{g,t}$ is the installed capacity at stage $t$
- $C_{g,t}$ is the `capacity` schedule, the existing capacity
- $\xi_{g,t}$ is the share lost since the previous stage, with
  $r_{g,t}$ (`annual_derating`, p.u./year) the rate of stage $t$ and
  $\tau_t$ the start of stage $t$ [h]
- $M_g$ (`expcap`) is the capacity per expansion module
- $m_{g,t}$ is the number of modules installed at stage $t$

A change of the `capacity` schedule between stages is an exogenous
addition or retirement (also across SDDP phase boundaries).  At the
first expandable stage there is no $\bar{C}\_{g,t-1}$ and the existing
capacity enters whole, $\bar{C}\_{g,t} = C\_{g,t} + M_g \cdot m\_{g,t}$:
existing capacity is never charged as a build.

**What `annual_derating` acts on.**  Only the capacity that the expansion
builds.  A build is at its full size in the stage that builds it and
loses the constant yearly share $r_g$ from then on, so
100 MW at 5 %/year are $100 \cdot 0.95^{k}$ MW after $k$ years (77.4 MW
after five), whatever the number of stages per year.  Builds of
different stages age together: each has lost $1-(1-r_g)^{a}$ at age $a$
years.  The existing capacity $C$ is the schedule of the inputs and is
not derated, with or without expansion; give a decreasing `capacity`
schedule to degrade it.  The annuity is not derated either: it is paid
on the MW built.  The age is measured in modelled hours, so with
representative periods a year counts for the hours it is modelled with.

#### Expansion Bounds

```math
0 \;\leq\; m_{g,t} \;\leq\; \overline{m}_{g,t}
\qquad \forall \; g, t
```

where $\overline{m}_{g,t}$ (`expmod`) is the maximum number of modules that
can be installed at stage $t$.

#### Maximum Capacity

```math
\bar{C}_{g,t} \;\leq\; \bar{C}_{g,t}^{\max}
\qquad \forall \; g, t
```

where $\bar{C}\_{g,t}^{\max}$ is `capmax` of stage $t$ when set, else

```math
\bar{C}_{g,t}^{\max} \;=\; C_{g,t} + \max_{\tau \le t}\, M_{g,\tau} \cdot \overline{m}_{g,\tau}
```

the existing capacity plus the largest expansion offered in stage $t$
or any earlier stage (global stage order, across SDDP phases).  For a
scalar `expmod` this is $C\_g + M\_g \cdot \overline{m}\_g$.  A stage
that offers less than an earlier one (e.g. `expmod: [100, 0]`, a build
allowed only in the first stage) does not cap the capacity carried from
the earlier build: with $M\_{g,t} \cdot \overline{m}\_{g,t}$ alone the
bound of such a stage was 0 and the carry-forward row forced the earlier
build to 0 (#1152).

#### Investment Cost Tracking

The annual investment cost is converted to an hourly rate and weighted by
the stage discount factor:

$$
\text{cost}(m_{g,t}) = \frac{K_g^{\text{cap}}}{8760} \cdot M_g \cdot
\frac{\delta_t \cdot T_t}{\sigma}
$$

where $T_t$ is the stage duration in hours.  When `annual_capcost` is
unset and `overnight_capcost` is given,
$K_g^{\text{cap}} = I_g \cdot \mathrm{CRF}(\rho_g, n_g)$, plus the
fixed O&M $F_g$ when `fixed_om_cost` is set (§4.3).

#### Retirement at the End of Life (opt-in)

A `CarrierProcess` or a `Demand` with `lifetime` $L$ [years] retires
each build when it reaches that age: the build of the stage starting
at $\tau\_s$ leaves the installed capacity, and its annuity and fixed
O&M leave the accumulated `capacost`, at the first stage $t$ with

```math
\tau_{t-1} - \tau_s < 8760\, L \le \tau_t - \tau_s
```

(the recursion of §5.18, "Commodities and carrier processes").  Unset
(default) = builds stay to the end of the horizon.  `economic_life`
only sets the annuity length; `lifetime` is the service life (e.g. a
GPU cohort of a `DataCenter`, 4–6 years).  Not combined with
`annual_derating`; a build and its retirement must fall in the same
phase.

#### Variable Type

By default, $m_{g,t}$ is a **continuous** variable (LP relaxation). When
`colint` is set on the component, $m_{g,t}$ becomes an **integer** variable
(MIP formulation).

### 5.12 User Constraints

In addition to the built-in constraints above, GTOpt supports
**user-defined linear constraints** that allow arbitrary linear
relationships between LP variables. User constraints are specified via
the `user_constraint_array` (inline) or `user_constraint_file`
(external JSON) fields in the planning input.

Each user constraint defines:
- A **sense** (`<=`, `>=`, or `=`)
- A **right-hand side** value, optionally a per-(stage, block)
  schedule (PAMPL `rhs [v_0, v_1, ...]` for one stage,
  `rhs [[...], [...], ...]` with one row per stage, or `rhs "field"`)
  that overrides the inline scalar block-by-block
- A set of **coefficient entries** mapping (component class, element
  UID, variable name) triples to coefficients

Coefficients are scalar by default but may also be **per-block
profiles** (the symmetric LHS analog of the per-block `rhs` schedule).
A term written `[c_0, c_1, \dots] * x` contributes, in the row built
for block ordinal $b$ within the stage,

```math
c_{\min(b,\,K-1)} \cdot x_{s,t,b}
```

where $K$ is the profile length; the last entry broadcasts to every
trailing block, so a profile shorter than the stage's block count still
resolves. A plain scalar coefficient $c$ is the special case of a
length-one profile (equivalently $c_b = c$ for all $b$). The resolved
per-block coefficient is treated identically to a scalar by the
dual-output scaling and variable-descaling paths. This models PLEXOS
constraints whose `Generation Coefficient` / `Units Coefficient` varies
within the horizon.

User constraints are added to the LP after all built-in constraints and
can reference any LP variable (generator output, line flow, battery SoC,
etc.).

**Soft constraints.** A constraint with a `penalty` $c^{\text{uc}}\_k$
gets a non-negative slack $z\_{k,s,t,b}$ (two, $z^{+}$ and $z^{-}$, for an
equality) that relaxes the row; the penalty is \$ per row unit per hour
of violation and is weighted **exactly like every other cost**
(`CostHelper`):

$$
\text{per-block row:}\quad
\pi_s \cdot \delta_t \cdot \Delta_b \cdot \kappa_k \cdot c^{\text{uc}}_k
\cdot z_{k,s,t,b},
\qquad
\text{span row:}\quad
\pi_s \cdot \delta_t \cdot \kappa_k(H) \cdot c^{\text{uc}}_k \cdot z_{k,s,t}
$$

where $\kappa_k = 1$ for `penalty_class = raw` and $\kappa_k = 3600$
(\$/m³ → \$/(m³/s)·h) for `hydro_flow`.  A *span row* covers more than
one block — a `daily_sum` day row or a `stage` / `phase` / `global` scope
row — and is already built as a span total, so its slack carries no
further $\Delta_b$ ($`\kappa_k(H) = 3600\,H`$ for `hydro_flow` over the
$H$ hours of the span).  Per-block slacks read back like a generator cost
(÷ $\pi_s \delta_t \Delta_b$), span slacks with the Energy basis
(÷ $\pi_s \delta_t$), so the reported dual of a binding `power` soft row equals
$c^{\text{uc}}_k$.  (Before 2026-11 the slack carried the raw
$c^{\text{uc}}_k$, without probability, discount or duration.)

> **See also**: [`INPUT_DATA.md`](../input-data.md) for the JSON
> format specification of user constraints and
> [User Constraints](../user-constraints.md) for the expression
> language.

#### Row Form, Scopes and Time Aggregation

A user constraint $k$ is the linear row

```math
\sum_{(x, b') \in \mathcal{T}_k(r)} a_{k,x,b'}\; w_{b'}\; x_{s,t,b'}
\;+\; \sigma_k\, z_{k,r} \;\;\{\le, \ge, =\}\;\; \text{rhs}_{k,r}
\qquad \forall\; r \in \mathcal{R}_k
```

over the instances $r \in \mathcal{R}_k$ set by its `scope` (and
restricted by its `for(...)` clause):

| `scope` | instances $r$ | built in |
|---|---|---|
| `block` (default) | one row per $(s, t, b)$; $\mathcal{T}_k(r)$ = the terms at $b$ | stage pass |
| `daily_sum: true` | one row per $(s, t, k)$ 24 h window $\mathcal{B}^{(k)}_t$, flushed at the day-ending block (C75) | stage pass |
| `stage` | one row per $(s, t)$; per-block terms must be wrapped in `sum{b in stage}` (C75) | stage pass |
| `phase`, `global` | one row per (scene, phase) LP (C75) | planning pass |
| `block` with a `week` / `month` window | one row per window, at its last block | stage pass |

$w_{b'} = \Delta_{b'}$ for an `energy` constraint (`constraint_type`)
or a `sum{b in …} dur[b] * …` term, and $w_{b'} = 1$ otherwise (a per-day
or per-stage count, e.g. $\sum$ startups $\le N$).  Element sums
`sum(generator(all: type="hydro").generation)` add one term per
element at the same $(s, t, b)$; per-block coefficient profiles
$a_{k,x,b'}$ broadcast their last entry.  $\sigma_k z_k$ is the soft
slack above ($\sigma_k = -1$ for $\le$, $+1$ for $\ge$, $z^+ - z^-$ for
$=$); without `penalty` the row is hard.  The row dual is read back
per its `constraint_type` (`power`: ÷ $\pi_s\delta_t\Delta_b$; `energy`
and span rows: ÷ $\pi_s\delta_t$; `raw`: unscaled).
<!-- source: include/gtopt/user_constraint.hpp, include/gtopt/constraint_expr.hpp, source/user_constraint_lp.cpp -->

**Time windows.**  A term `sum{b in W}` or `mean{b in W}` adds an
expression over a set of blocks $\mathcal{W}$ that may span several stages
of the phase.  Let $\tau_{b}$ be the start of block $b$ and $\Delta_{b}$ its
real hours.  In `rolling(H)` the row of block $b$ has

```math
\text{count: } \sum_{b' \,:\, \tau_b - H < \tau_{b'} \le \tau_b} x_{b'},
\qquad
\text{integral: } \sum_{b'}
\bigl|\,[\tau_{b'},\, \tau_{b'}+\Delta_{b'}] \cap
[\tau_b + \Delta_b - H,\; \tau_b + \Delta_b]\,\bigr|\; x_{b'}
```

On a typical period of $P$ hours $\tau_{b'}$ also takes the values
$\tau_{b'} - nP$, $n \ge 1$.  In `week` and `month` there is one row per
window, at its last block:

```math
\sum_{b' \in \mathcal{W}} n_{b'}\, x_{b'}, \qquad
\sum_{b' \in \mathcal{W}} n_{b'} \Delta_{b'}\, x_{b'}
```

where $n_{b'}$ is the number of times that the block happens in the
window: 1 on a chronological stage, the repetitions of the typical period
in a month, and $168 / P$ in a typical week.  `mean` divides the integral
by $H$, or by $\sum_{b' \in \mathcal{W}} n_{b'} \Delta_{b'}$.  Blocks
outside the horizon are left out; the row is then written only when it is
a relaxation (an upper limit of non-negative columns), or for a `mean`
over a week or a month.  A window that needs a block of another phase is
an error.
<!-- source: include/gtopt/time_windows.hpp, source/time_windows.cpp,
source/user_constraint_lp.cpp (lower_time_window) -->

#### User Decision Variables (`DecisionVariable`) and `UserModel`

A `DecisionVariable` $i$ adds a column $`x_i \in [\underline{x}_i, \overline{x}_i]`$ (unset lower bound: $0$, or $-\infty$ when it carries
an `obj_constant`; unset upper bound: $+\infty$) per instance of its
`scope` (`block`: per $(s,t,b)$, or a single block with `block`;
`stage`: per $(s,t)$; `phase` / `global`: per (scene, phase)).  Its
cost $c_i$ enters the objective as

```math
c_i\, x_i \;(\texttt{raw}),\qquad
\pi_s \delta_t \Delta_b\, c_i\, x_i \;(\texttt{power}),\qquad
\pi_s \delta_t\, c_i\, x_i \;(\texttt{energy}),
```

all divided by $\sigma$ like every cost.  With `state: true`
(coarse scopes only) the column is an SDDP state variable, coupled
across phases and present in every cut (§6.8).  A `UserModel` bundles
decision variables and user constraints under one tag; it builds
exactly the rows and columns of the standalone elements and only
renames their outputs (`UserModel/<tag>/…`).
<!-- source: include/gtopt/decision_variable.hpp, source/decision_variable_lp.cpp, include/gtopt/user_model_lp.hpp -->

#### Nonanticipative global decision variables

A `scope: "global"` DecisionVariable $x$ is one column per (scene, phase)
LP, shared by the scenarios $s \in S_c$ of scene $c$; across scenes the
copies $x_c$ are independent (each scene is its own LP). With
`nonanticipative: true` the active scenes $c \in \mathcal{C}$ are built
as one extensive-form LP per phase, which imposes

```math
x_c = x \qquad \forall\, c \in \mathcal{C},
```

by construction (a single column), while every other variable keeps its
scenario index. The objective of the merged LP is

```math
\min \; \sum_{s \in \bigcup_c S_c} p_s \, \mathrm{OPEX}_s
  \;+\; c_x \Big( \sum_{s \in \bigcup_c S_c} p_s \Big)\, \delta_t \, x
```

for an `energy` cost $c_x$ (discount $\delta_t$; a `raw` cost is charged
once at face value), i.e. the decision is paid once with the total
probability mass instead of once per scene with $\sum_{s \in S_c} p_s$.
Scene-level columns (other coarse decision variables, capacity
expansion) become shared as well. In multi-phase runs $x$ is then carried
across phases as an implicit state variable: every phase LP holds a copy
$x_p$ linked to the previous phase's ($x_p = x_{p-1}$, anchored at the
phase's last stage), and $c_x$ is charged in the first phase only.  The
copy is built in every phase even when the variable's `active` schedule
is off at that anchor stage, as long as it is active somewhere in the
horizon (otherwise the chain would break and the cost go uncharged).

### 5.13 Water Rights (FlowRight and VolumeRight)

User guides: [Irrigation agreements](../irrigation-agreements.md) and
[Storage and water values](../storage-and-water-values.md).

Hydro-dominated systems often operate under legally-binding irrigation
agreements that partition turbine discharge into distinct rights
categories with volume-dependent allocations. GTOpt implements this via
two generic LP elements that live **in parallel** to the physical hydro
topology: `FlowRight` ($i \in \mathcal{FR}$) and `VolumeRight`
($o \in \mathcal{VR}$). They are optionally *consumptive* (coupled to
the physical junction/reservoir balances) or purely virtual (a separate
ledger).

See the companion white paper §5 (`sec:rights`) for the full domain
narrative; the equations below port the formal statements and tie each
to the LP assembly code.

#### 5.13.1 Flow Rights

A `FlowRight` creates one extraction flow column $\xi_{i,s,t,b}$
[m³/s] per block, bounded by the resolved band

```math
f^{\min}_{i,t,b} \;\le\; \xi_{i,s,t,b} \;\le\; f^{\max}_{i,t,b}
```

(`fmin`, default 0 or, for a target without slack costs, the target;
`fmax`, default the target, else `fmin`; a per-unit usage cost, i.e.
zero target with a negative `uvalue`, is unbounded above).

Optionally capped further by a `bound_rule` (e.g. a volume-zone lookup):

```math
\begin{aligned}
\overline{\xi}_{i,s,t,b} \;\leftarrow\; \min\!\bigl(\overline{\xi}_{i,s,t,b},\; B_i(x)\bigr)
\end{aligned}
```

where $B_i(x)$ is the piecewise-linear rule evaluated on an axis $x$
(`RightBoundRule`).  With segments $(x_k, m_k, c_k)$ sorted by their
breakpoint $x_k$ (`volume`, `slope`, `constant`) and $k(x)$ the last
segment with $x \ge x_k$,

```math
B(x) \;=\; \min\bigl(\overline{B},\ \max(\underline{B},\ c_{k(x)} + m_{k(x)}\, x)\bigr),
```

with $\underline{B}$ = `floor` (default 0) and $\overline{B}$ = `cap`
(no cap when unset; an empty rule returns `cap`).  The axis is the
reservoir volume (`axis: reservoir_volume`, default: the start-of-phase
volume, refreshed by `update_lp` between SDDP iterations) or the
stage's calendar month (`stage_month`).  With `reservoirs` the volume
axis is the SUM over a reservoir set $`R_i`$,

```math
x_{s,t} \;=\; \sum_{r \in R_i} V^{\text{ini}}_{r,s,t},
```

each term read exactly as the single-reservoir axis reads its volume
(LP build: the predecessor phase's solved `efin` state, else the case
`eini`; `update_lp`: the stage-start volume of each reservoir), so a
one-element set is the single-reservoir rule.  The sum is a number
when the bound is set: like the single volume it is a step / ramp in
the state that the Benders cuts do not see (`state_bound_rule_check`).
The rule is evaluated outside the LP and only moves bounds and
right-hand sides, so the LP stays linear.

A target is owed only up to the cap.  With $`\hat\tau_{i,t,b}`$ the
`target` of the input,

```math
\tau_{i,s,t,b} \;=\; \min\bigl(\hat\tau_{i,t,b},\; \overline{\xi}_{i,s,t,b}\bigr),
\qquad
\underline{\xi}_{i,s,t,b} \;\leftarrow\; \min\bigl(f^{\min}_{i,t,b},\; \tau_{i,s,t,b}\bigr).
```

Both are recomputed from the input values each time the cap is
re-evaluated (`update_lp` in every forward pass, and every aperture or
sampled hydrology under `fmax_rule`): a cap that rises owes the target
again, and one that falls lowers it.  $`\tau`$ below is this effective
target.
<!-- source: source/flow_right_lp.cpp (resolve_block, reapply_bounds) -->

**Time resolution (`flow_mode`).**  `per_block` (default) has one flow
column per block; `stage_average` adds the stage-average column
$\bar{\xi}^h$ below, on which the kink and costs act; `stage_uniform`
has no per-block column: the single stage column $\bar{\xi}^h$ is the
served flow of every block balance.
<!-- source: source/flow_right_lp.cpp:46-69 -->

**Soft target (`target`, `fcost`, `uvalue`).**  The flow column has the
hard band $`[f^{\min}_{i,t,b}, f^{\max}_{i,t,b}]`$ (`fmin`, default 0;
`fmax`, default `target`, or `fmin`; both clamped by the bound rule
above).  A `target` $`\tau_{i,t,b}`$ (legacy `discharge`) is a kink
point: below it the shortfall costs `fcost` $`c^{f}_{i,t,b}`$, above it
the excess earns `uvalue` $`u_{i,t,b}`$ (a negative `uvalue` is a cost).
With both costs active the kink is one equality row and two slacks per
block, capped at $`\epsilon^{+} \le \overline{\xi} - \tau`$ and
$`\epsilon^{-} \le \tau - \underline{\xi}`$:

```math
\xi_{i,s,t,b} \;-\; \epsilon^{+}_{i,s,t,b} \;+\; \epsilon^{-}_{i,s,t,b}
\;=\; \tau_{i,t,b},
\qquad \epsilon^{\pm}_{i,s,t,b} \ge 0
\qquad \forall \; i \in \mathcal{FR},\; s,t,b \qquad \text{(C73)}
```

with costs $`c^{f}_{i,t,b}\, \omega_{s,t,b}\, \epsilon^{-}`$ and
$`-u_{i,t,b}\, \omega_{s,t,b}\, \epsilon^{+}`$ (\$ per m³/s and hour,
weighted like every block cost).  When only one cost is active the
slack is substituted into the flow column: `fcost` alone gives the
column cost $`-c^{f}\omega`$ plus the constant $`c^{f}\omega\,\tau`$
(and $`\epsilon^{-} = \max(0, \tau - \xi)`$ is reconstructed in the
output); `uvalue` alone gives $`-u\,\omega`$ plus
$`u\,\omega\,\tau`$.  The substitution is used only when $`\tau`$ is
fixed at the build.  A positive target under a volume `bound_rule` or an
`fmax_rule` keeps the row with its single slack
($`\xi + \epsilon^{-} = \tau`$ or $`\xi - \epsilon^{+} = \tau`$), so a
new cap is a right-hand-side change.  Without either cost a target is hard: the band
collapses to $`[\tau, \tau]`$ (a zero target is then ignored).
Unset `fcost` / `uvalue` inherit the model options `hydro_spill_cost`
/ `hydro_use_value` (\$/m³, times 3600): the first only on blocks with a
positive target, the second also on a right that withdraws water
(`junction_a` set).  Under
`flow_mode = "stage_average"` the same kink acts once per stage on the
stage-average column $`\bar{\xi}^{h}_{i,s,t}`$, with the
duration-weighted target $`\sum_b (\Delta_b/T_t)\,\tau_{i,t,b}`$.
<!-- source: source/flow_right_lp.cpp (resolve_bounds, attach_flow, slack_caps) -->

**Stage-average auxiliary.** When `use_average = true`, a stage-level
variable $\bar{\xi}_{i,s,t}^{h}$ plus an equality row:

```math
\begin{aligned}
\bar{\xi}_{i,s,t}^{h} \;-\; \sum_{b \in \mathcal{B}_t} \frac{\Delta_b}{T_t} \, \xi_{i,s,t,b} \;=\; 0
\qquad \forall \; i,\; s,t
\end{aligned}
```
<!-- source: source/flow_right_lp.cpp:246-274 -->

**Consumptive coupling.** When a `junction_a` reference is set, each
block's flow column is injected with coefficient $-1$ into the junction
balance row of §5.10, subtracting the extraction from the physical
water balance.  With `consumptive = false` (carry mode) the same column
is also injected with $+1$ into `junction_b`'s balance row, so the
served flow returns to the river.
<!-- source: source/flow_right_lp.cpp (consumptive coupling) -->

**Opt-in pass-through bypass.** Only when explicitly requested
(`use_bypass = true`, or — legacy implicit opt-in — `bypass_cost` or
`bypass_fmax` set) and both `junction_a` ($j_a$) and `junction_b`
($j_b$) are set (per-block / stage-average modes), a bypass column

```math
0 \;\leq\; \beta_{i,s,t,b} \;\leq\; \overline{\beta}_i
\qquad (\overline{\beta}_i = \texttt{bypass_fmax},\ +\infty \text{ if unset})
```

enters $j_a$'s balance with $-1$ and $j_b$'s with $+1$, priced at
`bypass_cost` $`\cdot\,\Delta_b`$ (scaled like every block cost).  It is
reported as `FlowRight/bypass_sol`.  A bare `junction_b` builds no arc:
it opens no water path that the output does not show.
<!-- source: source/flow_right_lp.cpp (bypass) -->

#### 5.13.2 Volume Rights

A `VolumeRight` is a virtual storage (built on the `StorageLP` base)
that tracks the remaining rights volume $\nu_{o,s,t,b}$ [hm³]. The
conversion factor $\alpha_o = \text{fcr}_o$ has default value
$0.0036$ hm³/((m³/s)·h) so that an extraction rate in m³/s integrated
over one hour produces a volume decrement in hm³.

**Balance (StorageLP template specialised for rights).**

```math
\begin{aligned}
\nu_{o,s,t,b} \;=\; \nu_{o,s,t,b-1} \cdot (1 - \mu_o^h \Delta_b) \;+\; \alpha_o\,\Delta_b\,\xi_{o,s,t,b}^{\text{sav}} \;-\; \alpha_o\,\Delta_b\,\xi_{o,s,t,b}^{\text{in}}
\qquad \forall \; o \in \mathcal{VR},\; s,t,b
\end{aligned}
```
<!-- source: source/volume_right_lp.cpp:161-214 (StorageBase::add_to_lp) -->

where $\xi_{o,s,t,b}^{\text{sav}}$ is an optional *saving* (deposit)
column created when a `saving_rate` schedule is present
(economy/reserved rights).

**Extraction bounds.**

```math
\begin{aligned}
0 \;\leq\; \xi_{o,s,t,b}^{\text{in}} \;\leq\; \overline{F}_{o,t,b}
\qquad \forall \; o,\; s,t,b
\\
\sum_{b \in \mathcal{B}_t} \alpha_o\,\Delta_b\,\xi_{o,s,t,b}^{\text{in}}
\;\leq\; \max(B_o(x),0)
\qquad \forall \; o,\; s,t \quad (\texttt{rule_cap})
\end{aligned}
```

The rule $B_o(x)$ yields a **volume** [hm³] (the same quantity used by
the seasonal reset below) and caps the volume drawn in the **stage**
($\alpha_o$ = 0.0036 hm³ per m³/s·h); a single block may draw all of
it, only `fmax` bounds a block.  (Until 2026-12 the rule was a per-block
rate cap $\max(B_o(x),0)/(\alpha_o T_t)$, which neither PLP nor the
agreements impose.)  $x$ is the reservoir volume at the start of the
stage (predecessor phase's `efin`, the case `eini` in the first phase)
and is refreshed by `update_lp` between SDDP iterations.
<!-- source: source/volume_right_lp.cpp (rule_cap row) -->

**Optional stage demand.** When $D_o > 0$, a deficit
$q_{o,s,t}^{\text{fail}} \geq 0$ [hm³] with objective cost
$`\pi_s\,\delta_t\,c_o^f`$ (scenario probability × stage discount, no
duration: the deficit is a stage volume, like every other stage
penalty) is added with the stage-integrated satisfaction row:

```math
\begin{aligned}
\sum_{b \in \mathcal{B}_t} \alpha_o\,\Delta_b\,\xi_{o,s,t,b}^{\text{in}} \;+\; q_{o,s,t}^{\text{fail}} \;\geq\; D_{o,t} \qquad \text{(C74)}
\qquad \forall \; o,\; s,t
\end{aligned}
```
<!-- source: source/volume_right_lp.cpp:313-346 -->

**Stock cost (`ecost`, `ecost_mode`).**  A rights cost
$c^e_{o,t,b}$ [\$/hm³] is charged, by default (`ecost_mode =
"per_stage"`), **once per stage** on the stage-end volume, sampled at the
stage's last block $b_N$:

```math
\pi_s\,\delta_t\, c^e_{o,t,b_N}\; \nu_{o,s,t,b_N}
\qquad \forall\; o \in \mathcal{VR},\; s, t
```

the PLP charge of the Maule Invernada economy cost,
`FO(vmdeif) = FVol · EconInvernCosto` on the stage-final economy volume
(`genpdmaule.f:529`, $\text{FVol} = \text{ScaleVol}/\text{FPhi}$, the
same discount weighting $\delta_t$).  On a periodic (cycle-scaled)
stage the charge rides the stage-end `efin` column instead of
$\nu_{o,s,t,b_N}$.  The legacy form, `ecost_mode = "per_block"` (gtopt
before 2026-12), charges every block's volume,
$`\sum_{b \in \mathcal{B}_t} \pi_s\,\delta_t\, c^e_{o,t,b}\, \nu_{o,s,t,b}`$,
i.e. $N_t$ times the held stock on an $N_t$-block
stage; it is still the default of the other storages (Reservoir,
Battery, …), whose `ecost` is a per-block holding cost
(`StorageOptions::ecost_mode`, `reservoir_enums.hpp`).
<!-- source: include/gtopt/storage_lp.hpp (StorageBase::add_to_lp, ecost_here) -->

**Free disposal (`forfeit`).**  With `forfeit: true` a zero-cost
column $\xi^{\text{ff}}_{o,s,t,b} \ge 0$ enters the balance with
$-\alpha_o\Delta_b$, the rights analogue of a spillway: unused rights
may be dropped, which keeps the ledger's state value non-negative in
SDDP cuts.  It is primal-neutral for depletion ledgers, not for
up-counters (`reset_value`) or debit sources.

**Seasonal reset.** When a `reset_month` is configured and the current
stage's calendar month matches, the initial-volume column is clamped to
the provisioned value for the new hydrological period (the first stage of
the horizon keeps `eini` unless `reset_at_start`):

```math
\begin{aligned}
\nu_{o,s,t,b_0} \;=\; \begin{cases}
B_o(x) & \text{if } \texttt{bound_rule} \text{ is set} \\
\overline{V}_{o,t} & \text{otherwise}
\end{cases}
\end{aligned}
```
<!-- source: source/volume_right_lp.cpp:230-237 -->

**Reset debit (`reset_debit_right`).**  With a debit right $`d`$ the
provision $`P_{o,t}`$ above is not pinned: the reset stage instead emits
the row `reset_debit` (PLP INICIOTEMP, genpdlajam.f:234-239), whose form
depends on `reset_debit_mode`:

```math
\begin{aligned}
\texttt{spent} \text{ (default)}:&\quad
  \nu_{o,s,t,b_0} + \nu_{d,s,t,b_0} = P_{o,t},
  & \nu_d = g \text{ (early spending, reset to 0)} \\
\texttt{remaining}:&\quad
  \nu_{o,s,t,b_0} - \nu_{d,s,t,b_0} = P_{o,t} - \overline{V}_{d,t},
  & \nu_d = \overline{V}_{d,t} - g \text{ (allowance, reset to } \overline{V}_{d,t})
\end{aligned}
```

with $`\nu_{o,s,t,b_0} \ge 0`$ and $`\overline{V}_{d,t}`$ the debit right's
`emax` at the stage's first block.  Both forms have the same feasible
set under $`g = \overline{V}_{d,t} - \nu_d`$; the `remaining` state has
the reservoir sign in SDDP cuts (more state, more future value), the
`spent` up-counter the opposite.  The row dual (`reset_debit_dual`) is
the same in both: the value of one more hm³ of provision $`P_{o,t}`$; the
debit state's marginal value is minus the dual per hm³ spent (`spent`)
and plus the dual per hm³ remaining (`remaining`).  An inactive debit right
leaves the provision pinned directly (both modes).
<!-- source: source/volume_right_lp.cpp (reset debit row) -->

**Consumptive coupling.** When a `reservoir` reference is set, the
extraction column is injected with coefficient $`+\alpha_o\,\Delta_b`$
into the energy balance row of the linked reservoir (§5.10), debiting
the physical water storage. A `right_reservoir` link analogously
couples a child right to a parent rights ledger with coefficient
$`-d_o\,\alpha_o\,\Delta_b`$ in the parent's energy row, where
$d_o$ = `direction` ($-1$, the default, is a withdrawal that debits
the parent like the physical coupling above; $+1$ is a supply that
credits it).
<!-- source: source/volume_right_lp.cpp:278-307 -->

#### 5.13.3 Operation Tables

An `OperationTable` adds no variable and no row.  Before each solve of
stage $t$ it evaluates its outputs in order,

```math
z_{k,s,t} \;=\; f_k\bigl(v^{\text{ini}}_{s,t},\; \nu^{\text{ini}}_{s,t},\;
  \bar{q}_{s,t},\; z_{s,t-1},\; x^{*}_{s,t-1},\; z_{1,s,t},\dots,z_{k-1,s,t}\bigr)
```

with the stage-start volumes $`v^{\text{ini}}`$ and right balances
$`\nu^{\text{ini}}`$, the stage-mean inflows $`\bar{q}`$, and the outputs and
the solution $`x^{*}`$ of the previous stage.  The values enter the LP as
data only:

```math
\begin{aligned}
z^{\min}_{s,t} \;\le\;& q_{o,s,t,b} \;\le\; z^{\max}_{s,t}
  && \text{(right bounds)} \\
\nu_{o,s,t,b_0} \;=\;& (1 - z^{\text{if}}_{s,t})\,\nu^{\text{ini}}_{o,s,t}
  + z^{\text{if}}_{s,t}\,z^{\text{set}}_{s,t} + z^{\text{add}}_{s,t}
  && \text{(stage-start balance)} \\
a^{\top} x \;\le\;& r + \textstyle\sum_k c_k\, z_{k,s,t}
  && \text{(user constraint)}
\end{aligned}
```

with $`z^{\text{if}} \in \{0, 1\}`$.  The Benders cuts treat $`z`$ as
constant, as they do with a stage-start bound rule: they do not carry the
effect of the state on the table.  A set balance has a zero cut slope on
its incoming value.
<!-- source: source/operation_table.cpp, source/operation_runner.cpp -->

### 5.14 LNG Terminal

An `LngTerminal` element $\tau \in \mathcal{LNG}$ models an LNG storage
tank whose inventory is coupled to gas-fired generators through their
heat rates. The formulation reuses the `StorageLP` balance template
(§5.7) with the following specialisations:

- `finp` = delivery inflow column $d_{\tau,s,t,b}^{\text{lng}}$
  (fixed-rate across the stage: bounds set to $D_\tau/T_t$);
- `fout` = the send-out into the gas network $r_{\tau,s,t,b}$ when
  `gas_node` is set (see *Send-out into a Gas Network* below), else 0;
  the linked generators' consumption is injected into the balance row
  below;
- `drain` = none: the flare is a column of the terminal's gas node
  (`surplus_mode = "flare"`, see *Send-out into a Gas Network*), never
  a tank outflow;
- `annual_standing_loss` = boil-off rate $`\lambda_\tau`$, its handling
  cost $`c^{\text{bog}}_\tau`$ (`boil_off_handling_cost` [\$/m³ LNG],
  default the flare O&M per m³ of LNG, $`c^{\text{fl}}_\tau\rho^g_\tau`$ =
  1.1 \$/m³) charged on the stock the loss term reads (below).

<!-- source: source/lng_terminal_lp.cpp:62-132 -->

#### Tank Volume Balance

```math
\begin{aligned}
e_{\tau,s,t,b}^{\text{lng}} \;=\;& e_{\tau,s,t,b-1}^{\text{lng}} \cdot (1 - \lambda_\tau^h\,\Delta_b) \\
& \;+\; \rho_\tau\,\Delta_b\,d_{\tau,s,t,b}^{\text{lng}}
  \;-\; \rho_\tau\,D_{\tau,t}\,x_{\tau,s,t}\,[b = b_1] \\
& \;-\; \rho_\tau\,\Delta_b\,\sum_{g \in \mathcal{G}_\tau} \frac{\eta_g^{hr}}{1-\alpha_\tau}\, p_{g,s,t,b} \\
& \;-\; \rho_\tau\,\Delta_b\,r_{\tau,s,t,b}
\qquad \forall \; \tau,\; s,t,b
\end{aligned}
```
<!-- source: source/lng_terminal_lp.cpp:134-164 -->

where $\mathcal{G}\_\tau$ is the set of generators linked to terminal
$\tau$, $\eta_g^{hr}$ is the generator's heat rate in m³/MWh (gas
delivered), $\alpha\_\tau$ the vaporizer fuel share
(`regas_fuel_share`, default 0 for seawater open-rack vaporizers;
0.015–0.02 for submerged-combustion vaporizers, set explicitly): a unit
draws $\eta^{hr}/(1-\alpha)$ m³ of LNG per MWh,
$\lambda\_\tau^h = \lambda\_\tau / 8760$, $x$ the rerouted share of the
cargo (arrival mode; uniform mode pro rata, see *Cargo Reroute*) and
$r_{\tau,s,t,b}$ the send-out into the gas network (only with
`gas_node`; absent otherwise).

The boil-off lost in block $b$,
$`\lambda^h_\tau\Delta_b\,e^{\text{lng}}_{\tau,s,t,b-1}`$, is charged its
handling cost in the objective (cost objective only; 0 under
`objective_mode = emissions`):

```math
\sum_{s,t,b} \pi_s\,\delta_t\; c^{\text{bog}}_\tau\,\lambda^h_\tau\,\Delta_b\;
e^{\text{lng}}_{\tau,s,t,b-1}
```

with $\pi_s$ the scenario probability and $\delta_t$ the stage
discount; the first block's term reads `eini` / the incoming state (a
constant within the phase).  It is
`StorageOptions::standing_loss_cost` of the storage template, added to
the cost of the previous-stock column.

The last term is added directly to the existing energy balance row by
setting

```math
\text{coeff}(\text{balance}_b, \; p_{g,s,t,b}) \;=\; \rho_\tau \cdot \frac{\eta_g^{hr}}{1-\alpha_\tau} \cdot \Delta_b
```

for each linked generator and each block.

#### Delivery Schedule

```math
\begin{aligned}
d_{\tau,s,t,b}^{\text{lng}} \;=\; \frac{D_{\tau,t}}{T_t}
\qquad \forall \; \tau,\; s,t,b
\end{aligned}
```
<!-- source: source/lng_terminal_lp.cpp:71-88 -->

This is `delivery_mode = "uniform"` (the default): the stage volume
$D\_{\tau,t}$ trickles in at a constant rate.  With
`delivery_mode = "arrival"` the whole stage volume lands at the start
of the stage — a ship berthing — the way the LNG annual delivery
program / inventory-routing models add a full cargo to the terminal
inventory on its arrival day [[56]](#ref56), [[57]](#ref57):

```math
d_{\tau,s,t,b_1}^{\text{lng}} = \frac{D_{\tau,t}}{\Delta_{b_1}},
\qquad d_{\tau,s,t,b}^{\text{lng}} = 0 \;\; (b \ne b_1)
```

and, with `room_bound` (default true in arrival mode), the tank must
have room for the whole cargo before the ship berths — the gas is
used in the previous stages, or what the plants cannot take goes out by
the terminal's outlet (`surplus_mode`: none for `hard`, the cargo
reroute for `reroute`, the gas-side flare for `flare`):

```math
e_{\tau,s,t}^{\text{start}} \;+\; \rho_\tau D_{\tau,t}
  \;+\; \rho_\tau V^{\text{sp}}_\tau\, n_{\tau,s,t}
  \;\le\; \overline{V}_{\tau,t,b_1}
```

$e^{\text{start}}$ is the level when the stage starts (the `eini`
column, the previous stage's closing level, or the SDDP `sini` state),
so the gas already in the tank has to be burnt in the previous stages.
The row dual (`LngTerminal/room_dual`, \$/m³, $\le 0$: the cost
decrease per m³ of extra room) is the endogenous value
of that forced use, i.e. the value of one more m³ of room: the
displaced-energy loss of using the gas earlier (e.g. coal instead of
diesel, `cases/lng_room_2s`) or of burning it against curtailed free
energy (`hard`; the bus price then floors at the curtailed renewables'
0 \$/MWh), else the outlet cost.  Under `reroute` the cargo earns its
net-back $v - c \ge 0$, so the reroute never lowers a value below zero:
the room row is slack when the cargo is sold whole, and a linked unit's
price is $c\_g + \rho\eta^{hr}\_g (v - c)/(1-\alpha)$ when the tank gas
is marginal (`cases/lng_bog_divert_2w`).  Under `flare` the room dual
is $\ge -(1-\alpha)\rho^g c^{\text{fl}}$ while the flare does not bind
(1.1 \$/m³ of LNG at the defaults: at most 0.33 \$/MWh off a CCGT at
0.3 m³/MWh); when the flare capacity binds (12 km³/h, a boil-off /
upset scale) the surplus is absorbed earlier by the burn and the dual
is the burn's (`cases/lng_bog_flare_2w`: −10 \$/m³, bus price
0 \$/MWh).  The outlet is chosen by the contract, never by a
penalty-priced slack: a high flare penalty would pass into the room
dual and from there into negative CMg.  Under `hard` a surplus the
plants and the network cannot take is an infeasible LP: a real data /
physics signal, handled in SDDP by the elastic filter.  The forced use
lowers the tank shadow value $\vartheta$ before the arrival and with it
the dispatch cost $c\_g + \rho\eta^{hr}\_g\vartheta$ of the linked
units — the Chilean NT GNL (2021) [[58]](#ref58) programming of an
excess inflexible volume through a final-volume constraint whose dual
enters the merit order; a negative nodal price can then only come from
a physical glut with no flexibility left (no renewables to curtail).
Without the row (`room_bound: false`, or `uniform`) only the
end-of-block bound $e^{\text{lng}} \le \overline{V}$ applies, so the
first block's own burn also makes room.  A first stage whose fixed
`eini` plus the cargo exceeds `emax` is infeasible and warned at build.
<!-- source: source/lng_terminal_lp.cpp (add_room_row) -->

#### Cargo Reroute (Diversion / Cancellation)

A contracted cargo need not land: LNG sale and purchase agreements let
the buyer divert a cargo (freely under FOB; under DES with the seller's
consent, typically sharing the extra profit), cancel it against a fee
(US FOB tolling: the sunk liquefaction fee) or resell it, and the
take-or-pay payment is due either way [[59]](#ref59).  The Chilean NT
GNL obliges a company with surplus regasified LNG to try, within four
days, to cancel, delay, sell, swap, redirect or partially unload the
cargo before the remaining excess is programmed as inflexible
[[58]](#ref58) (Arts. 5-15 to 5-18).  Under `surplus_mode = "reroute"`
one column per (scenario, stage) with a delivery $D\_{\tau,t} > 0$
releases a share $x$ of it:

```math
0 \le x_{\tau,s,t} \le \overline{x}_\tau
  \quad (x \in \{0,1\} \text{ (binary option)}),
\qquad
\text{cost } \pi_s\delta_t\,\bigl(c^{\text{div}}_{\tau,t} - v^{\text{div}}_{\tau,t}\bigr)\,D_{\tau,t}\,x_{\tau,s,t} \;\le\; 0
```

($\overline{x}$ = `diversion_max`, default 1).  $v^{\text{div}}$
(`diversion_value`, **required**) is the net-back of the rerouted
cargo: the resale or destination price − the freight / regas
differential − the seller's profit share; for a cancelled FOB cargo the
variable part saved (≈ 115 % Henry Hub + freight), the fixed fee being
sunk.  It is never defaulted to the historical cargo price.
$c^{\text{div}}$ (`diversion_cost`, default 0) is an optional
component of the net-back split out as data; no published source fixes
a physical diversion-cost constant.  Validation requires
$v^{\text{div}} \ge c^{\text{div}}$, so the column cost is a legitimate
revenue and the gas kept carries the opportunity cost
$v^{\text{div}} - c^{\text{div}} \ge 0$: rerouting never makes a tank
value or a bus price negative.  The purchase price stays a constant of
the objective (`delivery_cost`, paid whether the cargo lands or not).
The column acts on the cargo before it enters the tank: in arrival mode
the first block's balance and the room row,

```math
e_{\tau,s,t}^{\text{start}} + \rho_\tau D_{\tau,t}\,(1 - x_{\tau,s,t})
  + \rho_\tau V^{\text{sp}}_\tau n_{\tau,s,t} \le \overline{V}_{\tau,t,b_1},
```

in uniform mode every block's balance pro rata $\Delta\_b/T\_t$.  When
the gas is scarce the marginal m³ is either burnt or sold, and a linked
unit's price is $c\_g + \eta^{hr}\_g (v - c)/(1-\alpha)$ (unit test
"bus price = VOM + heat_rate x net-back").  Production-cost tools write
such flexibility per period and continuous (PLEXOS fuel contracts), the
delivery-program models per cargo and binary [[56]](#ref56),
[[57]](#ref57); `diversion_integer` gives the all-or-nothing form (a
MIP).  **Limitation:** the decision is taken with the information of
the arrival stage; SPAs require advance notice, so under SDDP a reroute
whose notice reaches into an earlier phase anticipates the arrival
phase's inflows.  A `diversion_notice` lag (decision in the phase that
contains *arrival − notice*, carried as a state) is not implemented
yet.  Outputs `LngTerminal/diversion_sol` [p.u.], `diversion_cost`
(reduced cost); PAMPL variable `lng_terminal("X").diversion`.
<!-- source: source/lng_terminal_lp.cpp (add_diversion) -->

#### Bounds, Flare and Costs

The deliveries are data: the column is fixed at the constant rate above
(none when $D\_{\tau,t} = 0$).  With `delivery_cost`
$c^{\text{del}}\_{\tau,t}$ [\$/m³] set, it is priced at
$`\pi_s \delta_t \Delta_b c^{\text{del}}_{\tau,t} d^{\text{lng}}_{\tau,s,t,b}`$
— a constant of the objective (the must-take contract cost: the total
cost is right, the dispatch unchanged); unset, the cargo is costless
(the former behaviour).  Under `model_options.lp_reduction` the pinned
delivery column is substituted out: $`\Delta_b D_{\tau,t}/T_t`$ moves to
the right-hand side of the tank balance (and of any envelope row) and
its contract cost to the objective constant — same optimum and tank
duals; `delivery_sol` and `lng_terminal.delivery` report the constant
rate (no reduced cost is written).  The linked generators' `gcost` must then hold
only their non-fuel VOM: the tank gas they burn is priced by the tank
balance dual (below), and a fuel cost in `gcost` would count it twice.  The flare
is a gas-side column of the terminal's gas node (see *Send-out into a
Gas Network*); the gas is first used by the linked plants (their
`gcost` is only the non-fuel VOM) or sent into the gas network; only
what they cannot take before the ship is flared.  Terminal emissions
are **reported, never priced** (no cap, price or allowance-pool term,
even when an emission zone exists), on the gas flared
$G^{\text{fl}} = \Delta\_b \text{fl}$ and the gas regasified
$G^{\text{rg}} = \rho^g \Delta\_b (\sum\_g \eta^{hr}\_g p\_g/(1-\alpha) + r)$
[km³] per block:

```math
\begin{aligned}
\text{CO}_2^{\text{fl}} &= f^{\text{co2}}_{\text{fl}} G^{\text{fl}}, &
\text{CH}_4^{\text{fl}} &= f^{\text{ch4}}_{\text{fl}} G^{\text{fl}}, \\
\text{CO}_2^{\text{rg}} &= \alpha f^{\text{co2}}_{\text{rg}} G^{\text{rg}}, &
\text{CH}_4^{\text{rg}} &= (\alpha f^{\text{ch4}}_{\text{rg}} + f^{\text{fug}}) G^{\text{rg}}
\end{aligned}
```

(`flare_co2_factor` 2.04 tCO₂/km³ = 56.1 tCO₂/TJ × 37.7 GJ/km³ × 96.5 %
combustion; `flare_ch4_factor` 0.0138 tCH₄/km³ = 2 % unburnt at 98 %
destruction, field sensitivity ≈ 91 % [Plant et al. 2022];
`regas_co2_factor` 2.11 and `regas_ch4_factor` 0.00097 per km³ of
vaporizer fuel; `regas_fugitive_factor` 0.000124 tCH₄/km³ = 0.018 % of
the throughput, Innocenti et al. 2023), written as
`LngTerminal/flare_{co2,ch4,co2e}_sol` and
`LngTerminal/regas_{co2,ch4,co2e}_sol` (CO₂ + 29.8 · CH₄, GWP100 AR6).
Under `objective_mode = emissions` both are counted instead
(`reported_emission_cost`): the flare column costs its CO₂-eq
$`f^{\text{co2}}_{\text{fl}} + 29.8 f^{\text{ch4}}_{\text{fl}}`$ per km³
in place of its O&M, every regasified km³ costs
$`\alpha f^{\text{co2}}_{\text{rg}} + 29.8 (\alpha f^{\text{ch4}}_{\text{rg}}
+ f^{\text{fug}})`$, and the cargo, spot and reroute costs are 0.  A
linked generator $`g`$ with no emission data of its own emits
$`h_{\tau g} f^{\text{comb}}_\tau`$ tCO₂/MWh (`combustion_co2_factor`,
default 1.268 tCO₂/m³) through a synthesized `EmissionSource`.  The
volume stays within the
per-block bounds
$\underline{V}\_{\tau,t,b} \le e^{\text{lng}}\_{\tau,s,t,b} \le \overline{V}\_{\tau,t,b}$
(`emin` / `emax`; the per-block floor is enforced while
`model_options.strict_storage_emin` is true, the default).  The
objective adds

```math
\pi_s\delta_t \sum_{b} \bigl( c^{e}_{\tau,t,b}\, e^{\text{lng}}_{\tau,s,t,b} +
  \Delta_b\, c^{\text{fl}}_\tau\, \text{fl}_{\tau,s,t,b} \bigr) +
  \pi_s\delta_t \bigl( c^{\text{sm}}_{\tau,t}\, s^{\text{sm}}_{\tau,s,t} +
  c^{\text{fin}}_\tau\, s^{\text{fin}}_{\tau,s} \bigr)
```

($c^e$ = `ecost`, charged once per block, not per hour) with the soft
floor at the end of each stage and the final target at the end of the
horizon:

$$
e^{\text{lng}}_{\tau,s,t,|\mathcal{B}_t|} + s^{\text{sm}}_{\tau,s,t} \ge V^{\text{sm}}_{\tau,t},
\qquad
e^{\text{lng}}_{\tau,s,T,|\mathcal{B}_T|} + s^{\text{fin}}_{\tau,s} \ge V^{\text{fin}}_\tau
$$

The soft-floor row exists only when `soft_emin` and `soft_emin_cost`
are both positive; the final-target slack only when `efin_mode`
resolves to soft (`efin_cost > 0`, or `efin_mode: "soft"`; otherwise the
`efin` row is hard).
<!-- source: source/lng_terminal_lp.cpp,
include/gtopt/storage_lp.hpp:835-1060 -->

#### Send-out Limits

With `sendout_max` $\overline{S}\_\tau$ and/or `sendout_min`
$\underline{S}\_\tau$ [m³/h] set, one row per block bounds the
regasified draw of the linked generators:

```math
\underline{S}_\tau \;\le\; \sum_{g \in \mathcal{G}_\tau} \eta^{hr}_g\, p_{g,s,t,b}
  \;\le\; \overline{S}_\tau \qquad \forall\; s,t,b
```

(an unset bound is open; no row when neither is set, or when
`enforce_sendout` is false, which restores the former behaviour of
ignoring both fields).  A block where no linked generator has a column
gets no row.  The linked draw is $\eta^{hr}\_g p\_g/(1-\alpha\_\tau)$
(the vaporizer fuel included).  With `gas_node` the send-out
$r_{\tau,s,t,b}$ always joins the row
($\sum_g \eta^{hr}_g p_g/(1-\alpha) + r$, also without linked generators): the row is the
vaporizer capacity, shared by the generators and the network, and its
dual (`LngTerminal/sendout_dual`) is the regas rent.  The flare at the
gas node is fed by $r$, so gas flared plus gas sent out never exceeds
the vaporizer capacity — by structure, with no extra row.

#### Send-out into a Gas Network

With `gas_node` $n(\tau)$ set, one column per block

```math
r_{\tau,s,t,b} \;\ge\; 0 \quad [\text{m}^3_{\text{LNG}}/\text{h}],
\qquad \text{cost } 0
```

drains the tank (the last term of the tank balance above, the
`StorageLP` `fout` column) and injects its gas into the node's balance
(§5.19):

```math
\text{balance}_{n(\tau),b}:\quad \cdots \;+\; (1-\alpha_\tau)\,\rho^{g}_\tau\, r_{\tau,s,t,b} \;-\; \text{fl}_{\tau,s,t,b} \;\cdots \;=\; \sum_{d\in n} D_d
```

$\rho^g\_\tau$ (`regas_factor`, default 0.6 km³ of gas per m³ of LNG:
1 m³ LNG ≈ 600 Sm³) converts the tank unit into the gas-balance unit.
The column has no cost: the gas is bought on the ship (`delivery_cost`,
`spot_cost`) and valued by the tank balance dual; the vaporizer keeps
the share $\alpha$ as its own fuel.  The flare
$0 \le \text{fl}\_{\tau,s,t,b} \le \overline{F}\_\tau$ [km³/h] (only
with `surplus_mode = "flare"`, which requires `gas_node`) leaves the
same node balance downstream of the vaporizers at cost
$\pi\_s\delta\_t\Delta\_b c^{\text{fl}}\_\tau$ (`flare_cost`, default
1.1/0.6 \$/km³ = 1.1 \$/m³ of LNG, the marginal O&M; `flare_capacity`
$\overline{F}$, default 12 km³/h = 20 m³ LNG/h, the boil-off /
unloading-vapour / upset scale of an import terminal, `0` = no column).
Flaring is for vapour and upsets (terminal practice: displacement →
recondenser → compression to the pipeline → flare), never a cargo
disposal route.  Stationarity of the (uncapped, interior) send-out
column gives

```math
(1-\alpha_\tau)\,\rho^g_\tau\,\lambda_{n(\tau),b} \;=\; \rho_\tau\,\Delta_b\,\vartheta_{\tau,b}
```

with $\lambda\_n$ the nodal gas price [\$/km³] and $\vartheta\_{\tau,b}$ the
tank balance dual: the gas price at the terminal node is the tank
value of the LNG per km³ of gas.  When $\overline{S}\_\tau$ binds the two
decouple by the send-out row dual.  Outputs:
`LngTerminal/regas_sol` [m³/h], `LngTerminal/gas_injection_sol`
$=(1-\alpha)\rho^g\_\tau r$ [km³/h] and `LngTerminal/flare_sol`
[km³/h].  Do not model the same regasification as a
`GasSupply` of type `lng_regas` at the node (validation rejects it).
A terminal without `gas_node` builds no column (the former LP).
<!-- source: source/lng_terminal_lp.cpp (add_regas_cols) -->

#### Generator Fuel Curve

By default a linked generator draws $\eta^{hr}\_g p\_g$ from the tank
(the link's scalar `heat_rate`).  With `use_generator_fuel_curve` and a
generator that has its own fuel curve, the draw is its fuel burn — the
same legs as a `Fuel` offtake — times the link factor
$\eta^{hr}\_g$ (m³ LNG per fuel unit; 1 when the curve is in m³/MWh):

```math
\eta^{hr}_g \Bigl(h_{g,1}\, p_{g} + \sum_{k \ge 1} (h_{g,k+1} - h_{g,k})\, s_{g,k}
  + F^{nl}_g\, u_g\Bigr), \qquad s_{g,k} \ge p_g - \overline{P}_{g,k},\; s_{g,k} \ge 0
```

with `pmax_segments` $\overline{P}\_{g,k}$ / `heat_rate_segments`
$h\_{g,k}$ (convex, increasing), or a scalar `Generator.heat_rate`, and
the committed no-load burn `Commitment.noload_fuel` $F^{nl}\_g$.  The
tank balance, the send-out rows and the PAMPL `fuel` reference use it,
so part load costs gas: the specific consumption
$(F^{nl} + h p) / p$ rises as $p$ falls.  The up-reserve backing below
values $r^{up}\_g$ at the top slope $\eta^{hr}\_g h\_{g,K}$, the most a
deployed MW can burn on a convex curve.  The segment slacks carry no
cost of their own unless the generator has a `Fuel`; the tank balance
dual prices them (a linked unit should not also reference a priced
`Fuel`, or its gas is paid twice).

#### Gas Backing of Reserves

A gas unit can only offer reserve it has gas to deliver.  With
`reserve_sustain_hours` $T\_\tau$ [h] set (unset = no rows, the LP is
unchanged), and $r^{up}\_{g}$ / $r^{dn}\_{g}$ the sum of the up / down
provisions of linked generator $g$ (`ReserveProvision`), per block:

```math
v_{\tau,s,t,b} \;-\; f_\tau\, T_\tau \sum_{g \in \mathcal{G}_\tau}
  \eta^{hr}_g\, r^{up}_{g,s,t,b} \;\ge\; \underline{V}_{\tau,t,b}
  \qquad (T_\tau > 0)
```

```math
\sum_{g \in \mathcal{G}_\tau} \eta^{hr}_g \left(p_{g,s,t,b} + r^{up}_{g,s,t,b}\right)
  \;\le\; \overline{S}_\tau
  \qquad (\overline{S}_\tau \text{ set and enforced})
```

$v$ is the end-of-block tank level, which already nets the block's
deliveries and burn: an empty tank offers no up reserve, and the
regasification capacity caps generation plus up reserve
(`LngTerminal/reserve_up_energy_dual`, `reserve_up_sendout_dual`).
`reserve_gas_usage` $a\_\tau$ [MWh/MW/h] adds the expected deployment
$+f\_\tau a\_\tau \eta^{hr}\_g \Delta\_b r^{up}\_g$ to the tank
balance (default 0).

Down reserve is gas-limited too: a gas unit lowers its output only from
what it generates, so the generic provision row
$r^{dn}\_g \le p\_g - \underline{P}\_g$ (with commitment
$r^{dn}\_g \le p\_g$) applies, and $p\_g$ is gas-backed through the
tank balance: with no gas $p\_g = 0$ and $r^{dn}\_g = 0$.  It needs no
gas beyond the generation it reduces.  A battery, by contrast, can also
offer down reserve by charging (more): native BESS rows
(`Battery.reserve_sustain_hours`) give
$r^{dn} \le (\overline{P}^{c} - p^{c}) + \kappa p^{d}$ ($\kappa = 1$ with
`reserve_discharge_credit`) and SoC room
$e + T \eta^{c} r^{dn} \le \overline{E}$: an idle battery below `emax` offers down reserve, an idle
full one none, a discharging full one up to its discharge.

#### Spot Cargoes

With `spot_cargo_volume` $V^{\text{sp}}\_\tau$ [m³] and
`spot_cargo_max` $\overline{n}\_{\tau,t}$ (cargoes per stage) both
positive, one column per (scenario, stage) buys optional cargoes:

```math
0 \le n_{\tau,s,t} \le \overline{n}_{\tau,t}
  \quad (n \in \mathbb{Z} \text{ when spot_integer}),
\qquad
\text{cost } \pi_s\delta_t\, c^{\text{sp}}_{\tau,t}\, V^{\text{sp}}_\tau\, n_{\tau,s,t}
```

($c^{\text{sp}}$ = `spot_cost`, \$/m³; a per-cargo cost, no block
duration).  The cargo arrives in the stage's **first block**: the term
$+\rho_\tau V^{\text{sp}}\_\tau n\_{\tau,s,t}$ enters that block's
tank balance, so the bound $e^{\text{lng}} \le \overline{V}$ on the
block's closing level only admits a cargo the tank has room for (net of
the block's own draw).  `spot_annual_max` $N\_\tau$ adds per planning
year $y$ (the 8760-h windows of the horizon; a stage belongs to the
window of its midpoint) and LP

```math
\sum_{t \in y} n_{\tau,s,t} \le N_\tau
```

(per phase in SDDP: a year that spans phases is capped in each).  The
column is the PAMPL variable `lng_terminal("X").spot`; outputs
`LngTerminal/spot_sol`, `spot_cost` (reduced cost, \$/cargo) and
`spot_annual_dual` (\$/cargo).  Integer slots make the case a MIP
(HiGHS / CPLEX, never CLP); unset fields leave the LP unchanged.

#### State Variable

With `use_state_variable` (default true) the end-of-stage volume is
shared with the next stage inside a phase and, at a phase boundary, is
an SDDP state variable (the next phase's `sini` column is fixed to its
trial value; the cuts carry its value).  The elastic filter prices a
violation of that copy at VOLL (`model_options.demand_fail_cost`)
× `energy_equivalent_factor` (default: the mean over the
linked generators of 1 / heat_rate, MWh/m³; see §6.13).  Without the state variable each stage is closed
with $e_{\text{end}} = e_{\text{ini}}$.
<!-- source: source/lng_terminal_lp.cpp:101-115,
include/gtopt/storage_lp.hpp:1052-1084 -->

#### Fuel Offtake Limits (Take-or-Pay)

A `Fuel` $f$ with price $P\_{f,t,b}$ gives each generator burning it
$`c_g = P_{f,t,b}\, h_g + c^0_g`$ (`heat_rate` × `price` + `gcost`).
`max_offtake` $\overline{O}\_{f,t}$ and `min_offtake`
$\underline{O}\_{f,t}$ bound the fuel burnt by the generators
$\mathcal{G}\_f$ of the fuel over each stage:

```math
\sum_{b}\sum_{g\in\mathcal{G}_f} h_g \Delta_b\, p_{g,s,t,b} - s^{\max}_{f,s,t} \le \overline{O}_{f,t},
\qquad
\sum_{b}\sum_{g\in\mathcal{G}_f} h_g \Delta_b\, p_{g,s,t,b} + s^{\min}_{f,s,t} \ge \underline{O}_{f,t}
```

The burn also includes the heat-rate segment legs and the no-load fuel
of a committed unit.  The slacks exist only when `max_offtake_cost` /
`min_offtake_cost` are set, at cost $\pi_s\delta_t c^{\max}\_f$ /
$\pi_s\delta_t c^{\min}\_f$ per fuel unit; otherwise the rows are hard.
With `max_offtake_per_block` / `min_offtake_per_block` the row is
written per block with right-hand side $\overline{O}\_{f,t}\Delta_b/T_t$
(resp. $\underline{O}\_{f,t}\Delta_b/T_t$) and one slack per block.  The
floor is a take-or-pay minimum purchase, the cap an allotment; neither
carries a shortfall or surplus to later periods (no make-up or
carry-forward bank).

`max_offtake_day` $`\overline{O}^{\text{day}}_{f,t,b}`$ [fuel unit/day]
adds one row per day $w \in \mathcal{W}_t$ (the days of §5.10 ter, from
the clock hour `offtake_day_start_hour`):

```math
\sum_{b \in w}\sum_{g\in\mathcal{G}_f} h_g \Delta_b\, p_{g,s,t,b} - s^{\text{day}}_{f,s,t,w}
\le \sum_{b \in w} \overline{O}^{\text{day}}_{f,t,b}\,\frac{\Delta_b}{24}
```

The right-hand side is the cap of the day times the share of the day
that the stage holds.  On a stage of load blocks and on a typical day it
is the mean day of the stage.  The slack exists only with
`max_offtake_day_cost`, at $\pi_s\delta_t$ times that cost.
<!-- source: source/day_cap_lp.cpp, include/gtopt/day_windows.hpp -->

A `FuelGroup` $k$ writes the same rows for the fuels
$\mathcal{F}_k$ together, with coefficients $`a_{k,f} > 0`$ [group unit
per fuel unit] (default 1) and the cap in group units per day:

```math
\sum_{b \in w}\sum_{f\in\mathcal{F}_k} a_{k,f}
\sum_{g\in\mathcal{G}_f} h_g \Delta_b\, p_{g,s,t,b} - s^{\text{day}}_{k,s,t,w}
\le \sum_{b \in w} \overline{O}^{\text{day}}_{k,t,b}\,\frac{\Delta_b}{24}
```

Its dual $`\mu_{k,w} \le 0`$ [$/group unit] adds
$`-a_{k,f}\,\mu_{k,w}`$ to the price of every fuel of the group in that
day.
<!-- source: source/fuel_group_lp.cpp, include/gtopt/fuel_group.hpp -->
<!-- source: source/fuel_lp.cpp:280-470, include/gtopt/fuel.hpp:206-305 -->

#### Value of Stored Gas

Let $\theta_{\tau,b}$ be minus the dual of the tank balance of block
$b$ (objective decrease per extra m³); the reported
`LngTerminal` energy-balance dual is
$\vartheta_{\tau,b} = \theta_{\tau,b}/(\pi_s\delta_t)$ [\$/m³] (sign already
flipped).
Stationarity of $e^{\text{lng}}_b$, of the flare column and of a linked
generator strictly between its bounds give

```math
\theta_{\tau,b} = (1-\lambda^h_\tau\Delta_{b+1})\,\theta_{\tau,b+1} -
  \pi_s\delta_t\, c^e_{\tau,t,b} + \nu^{\text{lo}}_{\tau,b} - \nu^{\text{up}}_{\tau,b},
\qquad
\vartheta_{\tau,b} \ge -c^{\text{fl}}_\tau/\rho_\tau,
\qquad
\lambda^{\text{bus}}_{n(g),b} = c_g + \rho_\tau\,\eta^{hr}_g\,\vartheta_{\tau,b}
```

so the dispatch cost of an LNG unit is the opportunity cost
$\rho_\tau\eta^{hr}_g\vartheta$, not the cargo price.  At the end of an
SDDP phase the volume is a cut state, and

```math
\theta_{\tau,\text{end}} = -\sum_k \upsilon_k\,\hat\mu_{k,\tau} -
  \pi_s\delta_t c^e_\tau + \nu^{\text{lo}} - \nu^{\text{up}}
```

with $\upsilon_k \ge 0$ the duals of the active cuts (summing to the
objective weight of $\alpha$) and $\hat\mu_{k,\tau} \le 0$ their slopes
on the tank volume (plus the `efin` dual in the last phase): the LNG
water value.  In a single LP without cuts or a final target the
leftover is worth nothing (it is left in the tank, or flared only if
the tank must make room).

- **Take-or-pay cargo** (fixed delivery, no LP cost): only
  $\vartheta$ prices the gas: zero, or negative down to
  $-c^{\text{fl}}/\rho$ (the flare O&M), while the tank must be emptied before a
  deadline; up to the cost of the displaced generation when gas is
  short.
- **Purchasable gas** at price $c^{\text{sp}}$ through a priced inflow
  $x \ge 0$ of the tank: $\rho\vartheta \le c^{\text{sp}}$, with
  equality while $x > 0$.  Continuous spot cargoes are such an inflow
  ($x = V^{\text{sp}} n$ in the stage's first block); with integer
  slots the dual of the fixed-integer LP prices only the marginal
  burn.
- **Refill vs operation.**  The contracted cargoes (`delivery_cost`)
  and the spot cargoes (`spot_cost`) are charged at their purchase
  price; the dispatch of the linked units uses $\vartheta$, the
  opportunity cost of the gas already in the tank, and a linked
  unit's `gcost` is only its non-fuel VOM (never the gas price again;
  validation warns on a priced `Fuel` of a tank-fed unit).  The
  diversion cost should then hold only the loss of releasing a cargo
  beyond its purchase price (fee net of the resale), not the price
  itself: a must-take cargo is paid in full whether it is burnt or
  flared, and $\vartheta \ge -c^{\text{fl}}/\rho$ is the value of a
  surplus m³.
- **Priced `Fuel` with offtake rows**: for a unit strictly between its
  bounds,
  $\lambda^{\text{bus}} = c^0_g + h_g(P_f - \hat\nu^{\min}_f + \hat\nu^{\max}_f)$
  with $\hat\nu = \nu/(\pi_s\delta_t)$.  A binding
  ToP floor lowers the effective gas price (below zero if hard and the
  gas has no other use); a soft floor bounds the reduction by
  $c^{\min}_f$.  A binding cap adds the scarcity rent
  $\hat\nu^{\max}_f \le c^{\max}_f$ (soft cap).

#### Converter Gas Tanks (`plexos2gtopt`)

`plexos2gtopt` models inflexible LNG cargoes and weekly gas allotments
as **Reservoir** tanks (state variables) drained by one Turbine per unit
with `production_factor` $=1/h_g$ and `flow_conversion_rate` $=1/24$
(volume unit = fuel/24).  `--lng-inflexible-mode storage` keeps the
fuel price and the source model's spill penalty; `offtake` (take-or-pay)
zeroes the tank fuel's price, frees the spill, and lets $\vartheta$
price the gas.  `--gas-bands-as-tanks {horizon,period}` turns each
capped gas band into a tank fed by its allotment (`--gas-refill
instant|ramp:<h>`), with `emax` = 0 at each deadline inside the horizon
and a soft cap as a purchase Flow priced $P_f + c^{\max}_f$; with one
allotment the objective equals the `Fuel` model,
$(P_f+c^{\max}_f)x + P_f(V-T) = P_f u + c^{\max}_f x$ for
$T = V + x - u$.  Each tank whose gas outlives the horizon gets its own
future-cost variable (a `DecisionVariable` with raw cost 1 and a user
constraint on the last block):

```math
\alpha^{\text{gas}}_\tau + g_\tau\, e_{\tau,\text{end}} \ge g_\tau V^{\text{use}}_\tau,
\qquad \alpha^{\text{gas}}_\tau \ge 0
```

i.e. future cost $g\_\tau\max(0, V^{\text{use}}\_\tau - e\_{\tau,\text{end}})$
and terminal value $\vartheta\_{\text{end}} \in [0, g\_\tau]$; $g\_\tau$ is
the band price × 24 or `--lng-inflexible-value {bundle,cuts,diesel}`,
and $V^{\text{use}}$ is `--gas-usable capacity` (what the units can
still burn before the deadline) or `full` (the end `emax`), at most the
last allotment that arrives inside the horizon in both cases.  One
$\alpha$ per tank is required: rows on one shared $\alpha$ give the
max of the tank values, not their sum.  These future costs serve the
single monolithic LP; under SDDP the tank values come from the cuts.
Details: [plexos2gtopt](../scripts/plexos2gtopt.md).
<!-- source: scripts/plexos2gtopt/_lng_inflexible.py,
scripts/plexos2gtopt/_gas_tanks.py:114-153 -->

#### Not Modelled

Spot cargoes (`spot_cargo_volume`, `spot_cargo_max`, `spot_cost`,
`spot_integer`, `spot_annual_max`; see *Spot Cargoes* above) and the
regasification limits (`sendout_min` / `sendout_max`, enforced by
default through `enforce_sendout`; see *Send-out Limits* above) are
modelled.  What remains outside the LP/MIP:

- the arrival date of a **scheduled** cargo (`delivery`) is data:
  choosing or rescheduling a contracted cargo is not a decision
  (releasing it is, see *Cargo Reroute*; spot slots are offered in the
  first block of each stage only); an arrival lands at the start of
  its stage, never mid-stage;
- an annual take-or-pay floor / DQT on the landed cargoes;
- make-up / carry-forward banks between contract periods (a shortfall
  or surplus against a take-or-pay floor is not carried over).

Under SDDP, integer spot slots (`spot_integer: true`) make the stage
problems MIPs; the backward pass relaxes the integer columns, so the
cuts come from the LP relaxation (valid, not tight); no convexified
(e.g. Lagrangian) cuts are built.

### 5.14 bis Emission Zone, Cap, and Allowance-Pool Banking

Emissions are modelled with three element types (user guide:
[Emissions](../emissions.md)):

- `Emission` $\epsilon \in \mathcal{EM}$ — pollutant registry
  (`co2`, `ch4`, `nox`, …);
- `EmissionZone` $z \in \mathcal{EZ}$ — a system-wide or regional scope
  covering pollutants $\epsilon$ with weights $\mu_{z,\epsilon}$
  (`emissions[].weight`, GWP-100 for a CO₂-eq basket, default 1), and an
  optional cap, cap cost and price;
- `EmissionSource` $\nu \in \mathcal{ES}$ — links generator $g(\nu)$ to
  zone $z(\nu)$ and pollutant $\epsilon(\nu)$ with a combustion rate
  $f\_{\nu,t}$ and an upstream rate $f^{\text{up}}\_{\nu,t}$ [t/MWh],
  and/or fuel-basis factors $\phi\_{\nu,t}$, $\phi^{\text{up}}\_{\nu,t}$
  [t per fuel unit] (`fuel_rate`, `upstream_fuel_rate`).
  Sources are also synthesised from `Generator.emissions[]`, from
  `Fuel.emission_factors[]` (one per covering zone: a t/MWh rate
  $h_g \cdot \kappa_f \cdot e\_{f,\epsilon}$ for a scalar `heat_rate`,
  else the fuel-basis factor $\kappa_f \cdot e\_{f,\epsilon}$, with
  $\kappa_f$ = `heat_content`, 1 when unset), and from the legacy
  `Generator.emission_rate` (pollutant `co2`).

There is **no** emission variable and no balance row: every contribution
is substituted onto the generator dispatch column $p_{g,s,t,b}$ with the
per-block coefficient

```math
\alpha^{\text{em}}_{\nu,t,b} \;=\; \mu_{z(\nu),\epsilon(\nu)}\,
  \bigl(1 - \eta^{\text{cap}}_{g(\nu),\epsilon(\nu),t}\bigr)\,
  \bigl(f_{\nu,t} + f^{\text{up}}_{\nu,t}\bigr)\,\Delta_b
\qquad [\text{t/MW}]
```
<!-- source: source/emission_source_lp.cpp -->

Fuel-basis factors act on the generator's fuel burn rate
$F_{g,s,t,b}$ [fuel units/h], substituted the same way onto its legs:

```math
F_{g,s,t,b} \;=\;
\begin{cases}
h_{g,t,b}\, p_{g,s,t,b} & \text{scalar or per-block } \texttt{heat_rate}\\
h_{g,1}\, p_{g,s,t,b} + \sum_{k=1}^{K-1} (h_{g,k+1} - h_{g,k})\,
  s_{g,k,s,t,b} & \texttt{heat_rate_segments}
\end{cases}
\;+\; h^{0}_{g}\, u_{g,s,t,b}
```

where $s\_{g,k}$ are the piecewise heat-rate slack columns and
$`h^{0}_{g}\,u_{g,s,t,b}`$ is the no-load burn of a committed unit
(`Commitment.noload_fuel`, PLEXOS `Heat Rate Base`, times the status
$u$; zero without a commitment).  A generator whose commitment carries
`noload_fuel` always uses the fuel basis.  The same
$`F_{g,s,t,b}\,\Delta_b`$ is the generator's contribution to its fuel's
offtake rows (`Fuel.max_offtake` / `min_offtake`, `fuel("X").offtake`);
the no-load fuel *cost* remains in `noload_cost`.  The
coefficient on each leg is
$`\mu\,(1-\eta^{\text{cap}})\,(\phi_{\nu,t} + \phi^{\text{up}}_{\nu,t})\,\Delta_b`$
times the leg's fuel coefficient, so the cap, price,
allowance-pool and CCS terms below apply to the exact piecewise or
per-block fuel burn.
<!-- source: source/emission_source_lp.cpp, GeneratorLP::fuel_burn_legs -->

where $\eta^{\text{cap}}\_{g,\epsilon,t}$ is the CCS capture fraction
(`Generator.emission_captures[].rate`, 0 when absent). A source whose
pollutant is not listed in its zone's `emissions[]` contributes nothing.
The emissions of a source in block $b$ are
$`\alpha^{\text{em}}_{\nu,t,b}\,p_{g(\nu),s,t,b}`$; they are reported
post-solve (`EmissionSource/emissions_sol`, net of capture and
unweighted).

**Price (emission tax).** When the zone sets `price`
$c^{\text{em}}_{z,t}$ [\$/t], every source adds to its generator's
objective coefficient

```math
\omega_{s,t,b}\; c^{\text{em}}_{z(\nu),t}\;
  \frac{\alpha^{\text{em}}_{\nu,t,b}}{\Delta_b}
\qquad \forall \; \nu,\; s,t,b
```
<!-- source: source/emission_source_lp.cpp:195-202,247-252 -->

No row is created.

**Emissions objective.** Under `model_options.objective_mode =
"emissions"` the generator dispatch slopes (`gcost`, fuel on the
`generation` column) and the fuel cost of the piecewise heat-rate
segment slacks are zeroed, and the price above is replaced by the zone
weight

```math
w_{z,t} \;=\;
\begin{cases}
1 & \text{zone } z \text{ without } \texttt{price}\\[2pt]
c^{\text{em}}_{z,t} \,/\, \hat c^{\text{em}}_{r,t} & \text{otherwise}
\end{cases}
\qquad
\hat c^{\text{em}}_{r,t} \;=\;
\begin{cases}
c^{\text{em}}_{r,t} & r \text{ set and priced, } c^{\text{em}}_{r,t} > 0\\
1 & \text{otherwise}
\end{cases}
```
<!-- source: source/emission_zone_lp.cpp (emission_objective_weight) -->

where $r$ is the reference zone (`model_options.emission_slack_zone`;
by default the only zone of a one-zone system, none with several zones).
Every other objective term $S$ — unserved demand, line overload, soft
pmin, user-constraint penalties, commitment costs, storage terminal
values, boundary cuts, CAPEX — keeps its coefficient, read as tCO₂-eq of
zone $r$ (the converters' `--only-emissions` overlay stamps those fields
in tCO₂-eq, e.g. 4.286 tCO₂-eq/MWh unserved). The objective is therefore

```math
\min\;\; \sum_{z} w_{z}\,E_{z} \;+\; S
\;=\; \frac{1}{\hat c^{\text{em}}_{r}}
  \Bigl[\sum_{z} c^{\text{em}}_{z}\,E_{z} \;+\; \hat c^{\text{em}}_{r}\,S\Bigr]
\qquad [\text{tCO}_2\text{-eq of } r]
```

— the money objective "price × (emissions + slack tonnes)" divided by
the constant $`\hat c^{\text{em}}_{r}`$: the same optimum, a dispatch that
does not change with the carbon price, and every dual (bus prices,
water values, battery energy values, cap duals) in tCO₂-eq of zone $r$
per unit. Multiply by $`\hat c^{\text{em}}_{r}`$ for money.
`emission_slack_zone = "none"` restores the earlier objective:
$`w_{z,t} = c^{\text{em}}_{z,t}`$ (1 when unset) and the segment fuel
cost kept. LP shape is identical to the cost objective; only objective
coefficients change.

**CCS cost.** A capture row with cost $c^{\text{ccs}}_{g,\epsilon,t}$
[\$/t captured] adds to the generator's objective coefficient

```math
\omega_{s,t,b}\;\eta^{\text{cap}}_{g,\epsilon,t}\;
  \bigl(f_{\nu,t} + f^{\text{up}}_{\nu,t}\bigr)\;
  c^{\text{ccs}}_{g,\epsilon,t}
\qquad \forall \; \nu,\; s,t,b
```
<!-- source: source/emission_source_lp.cpp:269-273 -->

**Standalone cap (no pool).** When `cap` $\overline{E}_{z,t}$
[t per stage] is set and the zone is *not* coupled to an allowance
pool, one row per (scenario, stage) sums the block tonnages:

```math
\sum_{b \in \mathcal{B}_t} \sum_{\nu:\,z(\nu)=z}
  \alpha^{\text{em}}_{\nu,t,b}\; p_{g(\nu),s,t,b}
  \;-\; s^{\text{cap}}_{z,s,t}
  \;\leq\; \overline{E}_{z,t}
\qquad \forall \; z \in \mathcal{EZ},\; s,t
```
<!-- source: source/emission_zone_lp.cpp:80-122 ;
source/emission_source_lp.cpp:238-242 -->

The slack $s^{\text{cap}}\_{z,s,t} \geq 0$ (`EmissionZone/cap_slack`)
exists only when `cap_cost` $c^{\text{cap}}\_{z,t}$ is set (soft cap);
its objective coefficient is $`\pi_s\,\delta_t\,c^{\text{cap}}_{z,t}/\sigma`$,
with no duration factor because the slack is an absolute tonnage.
Without `cap_cost` the cap is hard.

**Multi-stage cap window.** When the zone sets `cap_window`, the cap
$`\overline{E}_{z}`$ is a budget per window $W$ (consecutive stages:
`annual`, `monthly`, `horizon` or an integer stage count) and the
per-stage row above is replaced by a cumulative-emissions stock on the
common storage base (§5.7, `StorageLP`, the same stock an
`AllowancePool` banks): a free level $`C_{z,s,t,b}`$ [t]
(`EmissionZone/cumulative`) per block with the base's `energy_balance`

```math
C_{z,s,t,b} \;-\; C_{z,s,t,b-1}
  \;-\; \sum_{\nu:\,z(\nu)=z}
  \alpha^{\text{em}}_{\nu,t,b}\; p_{g(\nu),s,t,b} \;=\; 0
\qquad \forall \; z,\; s,t,b
```

```math
C_{z,s,t_W,\text{end}} \;-\; s^{\text{cap}}_{z,s,t_W} \;\leq\; \overline{E}_{z,t_W}
\qquad t_W = \text{last stage of window } W
```
<!-- source: source/emission_zone_lp.cpp (add_cap_window_to_lp) ;
source/emission_source_lp.cpp ; include/gtopt/storage_lp.hpp -->

$`C_{z,s,t,0}`$ is the previous stage's end level inside a window
(the same column inside a phase; across a phase boundary a `sini`
column linked to the previous phase's `efin` state variable, so the
backward pass builds Benders cuts on the remaining budget), and 0 at a
window's first stage: a fresh start column pinned at 0 (the base's
`break_stage_chain` inside a phase, an unlinked `sini`,
`skip_state_link`, across a phase boundary).  The level is free
(`StorageOptions::free_level`): net-negative sources may take it below
zero. The slack and its cost are as for
the per-stage cap. Windows follow the stage months when every stage
carries one (a new year when the month decreases, a new month when it
changes), else the accumulated stage durations (8760 h per year, 730 h
per month). `cap_window` excludes `allowance_pool`: a pool with
`eini` equal to the budget and no free allocation is the same
horizon-window cap with banking state $e_a = \overline{E}_z - C_z$.

**Endogenous price.** The dual $\lambda^{\text{cap}}\_{z,s,t} \leq 0$
of the cap row (`EmissionZone/cap_dual`, reported in \$/t after
removing $`\pi_s\,\delta_t/\sigma`$) is the scarcity price of the
pollutant: zero when the cap is slack, and with a soft cap
$|\lambda^{\text{cap}}\_{z,s,t}| \leq c^{\text{cap}}\_{z,t}$. When `price`
and `cap` are both set, the marginal tonne costs
$c^{\text{em}}\_{z,t} + |\lambda^{\text{cap}}\_{z,s,t}|$.

**Allowance-pool coupling (cap-and-trade with banking).** An
`AllowancePool` $a \in \mathcal{A}$ reuses the `StorageLP` balance
template (§5.7) to bank allowances across stages: its inflow `finp` is
the free-allocation column $\phi_{a,s,t,b}$ (fixed-rate
$F_{a,t}/T_t$, the grandfathering entitlement) and its state
$e_{a,s,t,b}$ [tCO₂] carries forward with annual decay $\lambda_a$.
Under `model_options.lp_reduction` the pinned $\phi$ column is
substituted out — $`\Delta_b F_{a,t}/T_t`$ moves to the balance
right-hand side (same optimum and bank duals; `free_allocation_sol`
and the PAMPL attribute report the constant rate).

When `EmissionZone.allowance_pool` references pool $a$, each source's
block tonnage $`\alpha^{\text{em}}_{\nu,t,b}\,p_{g(\nu),s,t,b}`$ is
injected as a **drawdown** into that pool's energy-balance row, and the
zone's own standalone cap row is **skipped**:

```math
\begin{aligned}
e_{a,s,t,b} \;=\;& e_{a,s,t,b-1}\,(1 - \lambda_a^h\,\Delta_b)
  \;+\; \Delta_b\,\phi_{a,s,t,b}
  \;+\; \beta_{a,s,t,b}
  \;-\; \sum_{z:\,a(z)=a}\; \sum_{\nu:\,z(\nu)=z}
    \alpha^{\text{em}}_{\nu,t,b}\; p_{g(\nu),s,t,b}
\qquad \forall \; a,\; s,t,b
\end{aligned}
```
<!-- source: source/emission_source_lp.cpp:254-261 ;
source/allowance_pool_lp.cpp -->

**Auction purchases (cap-and-trade market).** When `auction_price`
$\rho_{a,t,b}$ is set, an `auction` column $\beta_{a,s,t,b}$ [tCO₂]
lets the bank buy allowances on the market instead of abating
emissions:

```math
0 \;\leq\; \beta_{a,s,t,b} \;\leq\; \overline{B}_{a,t,b},
\qquad \text{obj} \mathrel{+}= \rho_{a,t,b}\,\pi_s\,\delta_t\,\beta_{a,s,t,b}
```
<!-- source: source/allowance_pool_lp.cpp -->

where $\overline{B}\_{a,t,b}$ is `auction_cap`, $\pi_s$ the scenario
probability, and $\delta_t$ the stage discount. The price carries
**no** duration factor because $\beta$ is an absolute tonnage (contrast
the free-allocation rate $\phi$, whose energy-row coefficient is
$\Delta_b$). The marginal allowance value — the dual of the bank
balance — is thus capped at $\rho\_{a,t,b}$: the LP abates only while
abatement is cheaper than buying.

Because the bank obeys $e\_{a,s,t,b} \geq \underline{E}\_a$ (default
$0$) at every block and an optional terminal target
$e\_{a,\cdot,\text{end}} \geq E_a^{\text{fin}}$ (soft if
$E_a^{\text{fin,cost}}$ set), the cumulative emission cap becomes a
multi-stage budget with banking: unused allowances roll forward and
the marginal value of an allowance is the dual of the bank balance,
not a fixed per-stage price. `AllowancePoolLP` is assembled before
`EmissionSourceLP` (collections ordering), so the energy rows exist when
the sources inject their drawdown.

### 5.15 Unit Commitment (3-bin)

User guide: [Unit commitment](../unit-commitment.md).

A `Commitment` element attaches to a generator $g \in \mathcal{UC}$ and
introduces the classical three-binary (status / startup / shutdown)
unit-commitment formulation. Status, startup and shutdown variables
live on the **commitment period** grid $p \in \mathcal{P}\_t^g$ (a
coarsening of the block grid so that startup decisions align with
enforcement periods); each block within the period references the same
status column $u\_{g,s,t,p(b)}$.

The same element may instead gate a dispatchable demand (`demand`) or
one operating mode of a battery (`battery` + `mode`, §5.8 *Charge /
Discharge Rate Floors*); the rows below then act on the served load
$\ell\_{d,s,t,b}$ in place of $p\_{g,s,t,b}$.

#### Variables

```math
\begin{aligned}
u_{g,s,t,p}, \; v_{g,s,t,p}, \; w_{g,s,t,p} \;\in\; \{0,1\}
\qquad \forall \; g \in \mathcal{UC},\; s,t,p
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:219-268 -->

(Binary is relaxed to $[0,1]$ continuous when `relax = true` or in SDDP
continuous phases.)

#### C1 — Status Transition Logic

```math
\begin{aligned}
u_{g,s,t,p} \;-\; u_{g,s,t,p-1} \;-\; v_{g,s,t,p} \;+\; w_{g,s,t,p} \;=\; 0
\qquad \forall \; g,\; s,t,p > 0
\end{aligned}
```

For the first period the RHS becomes the initial status:

```math
\begin{aligned}
u_{g,s,t,0} \;-\; v_{g,s,t,0} \;+\; w_{g,s,t,0} \;=\; u_g^{\text{init}}
\qquad \forall \; g,\; s,t
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:272-289 -->

#### C2 — Startup/Shutdown Exclusion

```math
\begin{aligned}
v_{g,s,t,p} \;+\; w_{g,s,t,p} \;\leq\; 1
\qquad \forall \; g,\; s,t,p
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:291-304 -->

Integrality: $u$ is binary; `initial_status` is rounded at 0.5.  C1
and the exclusion alone admit $v = w = \tfrac12$ for a unit that stays
on or off, which the start/stop ramp terms of C4 / C5 reward, so $v$,
$w$ follow `transition_integrality` (per unit, else `model_options`):
`auto` (default) and `binary` declare them binary, `continuous` keeps
them in $[0, 1]$, and `selective` keeps them in $[0, 1]$ except for the
units that need integrality (below).  (The rows $v \le u$, $w \le 1 - u$ that made
continuous $v$, $w$ exact for an integral $u$ — Knueven, Ostrowski &
Watson 2020; Rajan & Takriti 2005 — were removed on 2026-11-26: see
`docs/unit-commitment.md` §4.2 C3.)  The start-up tier
selectors follow `startup_tier_integrality` (default `continuous`: the
tier rows are an interval matrix, totally unimodular once $v$, $w$ are
integral).  `relax`, `continuous_phases` and `--no-mip` relax all of
them together.

**Selective transition integrality** (`transition_integrality =
selective`).  Let $\mathcal{R}^{\text{safe}}_g$ be the rows of unit
$g$ that a tie can be lowered out of: C1 (incl. the cross-stage and
cyclic links), C2, the min up / down rows (incl. their cross-stage
continuations) and the max-starts rows.  After the whole (scene, phase)
LP is assembled, $v_g$, $w_g$ are declared binary for every period iff

```math
\exists\, r \notin \mathcal{R}^{\text{safe}}_g :\;
  a_{r,v_{g,p}} \ne 0 \;\lor\; a_{r,w_{g,p}} \ne 0
\quad\text{or}\quad
\exists\, p :\; c_{v_{g,p}} < 0 \;\lor\; c_{w_{g,p}} < 0
```

(ramp rows C4 / C5 with $SU \cdot v$, $SD \cdot w$, start-up tier rows,
power-based rows, min-starts rows, user / PAMPL rows, a negative cost),
and kept continuous in $[0, 1]$ otherwise.  The test reads the finished
LP, so it does not depend on the assembly order of elements and user
constraints.  *Exactness.*  With $u$ integral, C1 and C2 give
$v_{g,p} - w_{g,p} \in \lbrace -1, 0, 1 \rbrace$; $\pm 1$ forces the pair integral and
$0$ leaves $v_{g,p} = w_{g,p} = x \in [0, \tfrac12]$.  Setting both to 0
keeps C1, C2, $\sum_q u_q - n \cdot v_p \ge 0$,
$\sum_q u_q + n \cdot w_p \le n$ and $\sum v \le N$ satisfied and changes
the objective by $-(c_v + c_w) \cdot x \le 0$, so every solution of the
selective model maps to a solution of the exact model with the same or a
lower cost: the two MIPs have the same optimal value.  The output writes
each pair as $\operatorname{round}(v - m)$, $\operatorname{round}(w - m)$
with $m = \max(0, \min(v, w))$, i.e. the exact model's 0 / 1.  On the CEN
PCP 12 h case this keeps 27 of 1,134 units binary (3,984 instead of
10,344 binaries) and HiGHS finishes in 1,200 s instead of 3,038 s at the
same 0.5 % gap.

**Across stages of one phase** (`model_options.commitment_cross_stage`,
default `true`).  Consecutive chronological, non-cyclic stages of the
same phase are one LP, so the first period $p_0$ of stage $t$ continues
the last period $p_{\text{last}}$ of stage $t-1$ instead of restarting
from `initial_status`:

```math
u_{g,s,t,p_0} - u_{g,s,t-1,p_{\text{last}}} = v_{g,s,t,p_0} - w_{g,s,t,p_0}
```

with $u_{g,s,t-1,p_{\text{last}}} = 0$ when the unit had no dispatch at
$t-1$ (pmax = 0 there) or the commitment, its generator or its demand
was inactive there (`active = 0`).  When the stage boundary is not a
`commitment_breaks` hour (both pieces lie in one daily cell),
$v_{g,s,t,p_0} = w_{g,s,t,p_0} = 0$: the cell has one status.  The
backward ramp rows C4 / C5 of the first block use
$p_{g,s,t-1,\text{last}}$ and $u_{g,s,t-1,\text{last}}$ in place of
`initial_power` / `initial_status`, and a min up (down) window that
starts in stage $t-1$ and runs past its end adds, over the window $W$
continued into stage $t$, the row

```math
\sum_{q \in W} u_q \ge |W| \cdot v_p
\qquad \Bigl(\sum_{q \in W} u_q + |W| \cdot w_p \le |W|\Bigr)
```

(the truncated row of stage $t-1$ stays).  The start-up tiers C9 /
C10 look back the same way: a start early in stage $t$ counts the
shutdowns $w$ of the linked earlier periods inside its hot / warm
windows (a 3 h outage across the boundary is a hot start, as in one
stage), and the initial offline time (`initial_hours`) prices a window
that reaches back to the last restart point (the horizon start or a
stage that started from `initial_status`).  After a stage the unit
spent off (pmax = 0 or inactive) the offline time is unknown: such a
start is priced by the in-window shutdowns only.  A phase boundary
(another LP: SDDP / cascade phases) keeps `initial_status`, and so does
a chronological stage that follows a non-chronological one (the block
formulation has no last period).  The backward ramp rows C4 / C5 of the first block of a
later phase are **not** written: the previous phase's dispatch lives in
another LP and generation is no state variable, so there is no
$p_{g,s,t-1,\text{last}}$ to reference, and the horizon value
`initial_power` describes $t = 0^-$ only (#1099).  The ramp
across a phase boundary is therefore not enforced.  `false` restores
the per-stage restart.

#### C3 — Generation Bounds Coupled to Status

```math
\begin{aligned}
p_{g,s,t,b} \;-\; \overline{P}_{g,t,b}\,u_{g,s,t,p(b)} \;\leq\; 0
\qquad \forall \; g,\; s,t,b
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:346-362 -->

```math
\begin{aligned}
p_{g,s,t,b} \;-\; \underline{P}_{g,t,b}\,u_{g,s,t,p(b)} \;\geq\; 0
\qquad \forall \; g,\; s,t,b
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:364-377 -->

$\overline{P}_{g,t,b}$ is the upper bound of the gated column (the
generation column, or the served-load column of a demand target).  It is
the big-M of the first row and the default of the ramp, start / shut-down
ramp and operation-wear terms below, so a commitment that uses it — a
conditional `pmin`, ramps, wear, start-up / shut-down / no-load costs,
the power-based rows, a u-gated reserve, or the battery charge /
discharge exclusivity — needs it finite: otherwise the LP build fails
(field `pmax`) and `validate_planning` reports it first, instead of
writing the unbounded sentinel into the matrix.  A commitment that uses
none of these on an unbounded column has a vacuous gate
($p \le \infty \cdot u$): its first row is omitted.  This is the
cost-free legacy `uc_<bat>_gen` (`battery_commitment_synthetic`) of a
battery with no power rating.  A bus-form battery without `pmax_discharge` takes
$\overline{P}$ of its `<bat>_gen` from its power axis when it has one —
the largest per-stage `power_capmax`, else `power_capacity` +
`power_expcap`·`power_expmod` (expandable), else the fixed
`power_capacity` — a value the converter capacity row never lets the
discharge reach, so it only provides a finite big-M.  As a general
safety net, `LinearProblem::flatten` rejects any matrix coefficient whose
physical or scaled value is NaN, $\pm\infty$ or at / past the solver
infinity.

#### C3 bis — Prohibited Operating Zones (`Commitment.prohibited_zones`)

The zones $`(Z^{lo}_{g,j}, Z^{hi}_{g,j})`$ [MW], sorted and clipped to
$`[\underline{P}_{g,t,b}, \overline{P}_{g,t,b}]`$ (zero-width bands
dropped), leave the allowed bands $`[L_{g,k}, U_{g,k}]`$, $`k = 0..K`$.  With
$`K \ge 1`$ each block gets band binaries $`y_{g,k,s,t,b}`$:

```math
\begin{aligned}
\sum_{k} y_{g,k,s,t,b} - u_{g,s,t,p(b)} &= 0
  &&\text{(zone-select)}\\
p_{g,s,t,b} - \sum_{k} U_{g,k}\,y_{g,k,s,t,b} &\le 0
  &&\text{(zone-upper)}\\
p_{g,s,t,b} - \sum_{k} L_{g,k}\,y_{g,k,s,t,b} &\ge 0
  &&\text{(zone-lower)}\\
y_{g,k,s,t,b} &\in \{0,1\}
\end{aligned}
```

With one (narrowed) band $u$ replaces $y$ ($L_0 u \le p \le U_0 u$, no
zone_select); with no band left $u_{g,s,t,p(b)} \le 0$.  For one block the
aggregated envelope has the same LP relaxation as the disaggregated
$L_k y_k \le g_k \le U_k y_k$, $p = \sum_k g_k$ (Lee & Breipohl 1993).
Each up / down headroom row of a `ReserveProvision` of the unit gets a
copy inside the band (class ReserveProvision, zone_up_provision /
zone_dn_provision):

```math
\begin{aligned}
p_{g,s,t,b} + \sum r^{up}_{s,t,b} - \sum_{k} U_{g,k}\,y_{g,k,s,t,b} &\le 0\\
p_{g,s,t,b} - \sum r^{dn}_{s,t,b} - \sum_{k} L_{g,k}\,y_{g,k,s,t,b} &\ge 0
\end{aligned}
```

Emitted only when the status is integer: chronological stage, not
`relax`, not a continuous phase, `energy_block` formulation and
`method = monolithic`; never under SDDP / cascade and no relaxed form.
`model_options.use_prohibited_zones = false` drops all of it.
<!-- source: source/commitment_lp.cpp (zones_apply, add_zone_block,
add_zone_reserve_rows) -->

#### C4 — Ramp-Up

```math
\begin{aligned}
p_{g,s,t,b} \;-\; p_{g,s,t,b-1} \;-\; R_g^{\text{up}}\Delta_b\,u_{g,s,t,p(b-1)} \;-\; F_b\,\text{SU}_g^{\text{ramp}}\,v_{g,s,t,p(b)} \;\leq\; 0
\qquad \forall \; g,\; s,t,b > 0 \qquad \text{(C64)}
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:379-404 -->

#### C5 — Ramp-Down

```math
\begin{aligned}
p_{g,s,t,b-1} \;-\; p_{g,s,t,b} \;-\; R_g^{\text{dn}}\Delta_b\,u_{g,s,t,p(b)} \;-\; F_b\,\text{SD}_g^{\text{ramp}}\,w_{g,s,t,p(b)} \;\leq\; 0
\qquad \forall \; g,\; s,t,b > 0
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:406-430 -->

#### C4r / C5r — Ramp Shared with the Reserve (`reserve_ramp_minutes`)

Optional, with $`\tau`$ the delivery time of the reserve in hours and
$`\sigma_b = \min(1, \tau/\Delta_b)`$; $`r^{\pm}_{i}`$ are the online
provisions of the unit:

```math
\begin{aligned}
\sigma_b\,(p_{b} - p_{b-1}) + \sum_i r^{+}_{i,b} &\leq \sigma_b\,\bigl(R^{\text{up}}\Delta_b\,(u_{p(b-1)} + F_b\,v_{p(b)}) + F_b\,\text{SU}^{\text{ramp}}\,v_{p(b)}\bigr) \\
\sigma_b\,(p_{b-1} - p_{b}) + \sum_i r^{-}_{i,b} &\leq \sigma_b\,\bigl(R^{\text{dn}}\Delta_b\,u_{p(b)} + F_b\,\text{SD}^{\text{ramp}}\,w_{p(b)}\bigr)
\end{aligned}
```
<!-- source: source/commitment_lp.cpp CommitmentLP::add_reserve_ramp_rows -->

$`F_b = 1`$ when block $b$ is the first block of its commitment period
$`p(b)`$ and 0 otherwise: the start / stop allowance is granted once, in
the block where $v$ / $w$ take effect.  $`\text{SU}^{\text{ramp}}_g`$
and $`\text{SD}^{\text{ramp}}_g`$ are amounts in MW, **not** rates:
unlike $`R^{\text{up}}_g \Delta_b`$ they are not multiplied by the block
step.  An unset ramp rate or allowance defaults to the generation upper
bound $`\overline{P}_{g,t,b}`$ (no limit), and the rows exist only when
at least one of the four fields is set.  In the first block the
start-up allowance stays on the $v$ column,
$`p_{g,s,t,0} - \text{SU}^{\text{ramp}}_g v_{g,s,t,0} \le P^0_g + R^{\text{up}}_g\Delta_0 U^0_g`$.

At the first block of a stage ($b = 0$) the lagged terms $p_{g,s,t,-1}$ and
$u_{g,s,t,p(-1)}$ are the scalar boundary values $P_g^0$ and $U_g^0$
(`initial_power`, `initial_status`), moved to the RHS.  When `initial_power`
is unset, $P_g^0$ falls back to the generator's `initial_generation` at the
horizon start (first stage of the first phase) and to 0 elsewhere.  The same
$P_g^0$ = `initial_generation` is the value of `generation_prev` at the first
horizon block in user constraints.  At the first block of a LATER phase
(its predecessor stage is in another LP) neither applies: C4 / C5 are not
written there, and a user-constraint row with a `<attr>_prev` term is not
emitted at that block (#1099; formerly the term read 0, which
turned $p - p_{\text{prev}} \le R$ into $p \le R$, infeasible for a
must-run floor above $R$).

Here $\Delta_b$ is the REAL time step of block $b$: on a stage with
`period_hours` (typical period with weighted blocks, see §5.7)
$`\Delta_b = d_b\,\kappa_t`$, otherwise the block duration.  Minimum
up / down times, commitment periods and start windows also count real
hours.

On point-sampled stages (default `ramp_formula = "backward"`) the rows
are the interval slopes, written scaled by
$h_k = t_k - t_{k-1}$ (no $1/h$ coefficients):

```math
{}-R^{dn}_g h_k\,u_{g,k} - \text{SD}_g\,w_{g,k}
\;\le\; P_k - P_{k-1} \;\le\;
R^{up}_g h_k\,u_{g,k-1} + \text{SU}_g\,v_{g,k},
```

with the cyclic wrap $h_0 = t_0 + H - t_{N-1}$ ($H$ = `period_hours`).
The start / stop allowance uses the $v$ / $w$ of the same interval.

#### C4/C5 — Ramp Limits with `ramp_formula = "central2"` (provisional, not recommended)

`central2` is a convex combination of the two adjacent interval slopes:
a zig-zag dispatch (the checkerboard null vector, with the wrap) passes
it although every interval slope violates the limit.  It is opt-in and
`validate_planning` warns.

For non-uniform node grids (Chebyshev typical weeks) the ramp limits
bound the derivative at the node times $t_k$ (`Block.time`, default the
block midpoints in real time), $h_- = t_k - t_{k-1}$,
$h_+ = t_{k+1} - t_k$:

```math
P'(t_k) \approx
\begin{cases}
\dfrac{h_-^2 P_{k+1} - h_+^2 P_{k-1} + (h_+^2 - h_-^2) P_k}
      {h_+ h_- (h_+ + h_-)} & 0 < k < N \\[2ex]
(P_1 - P_0)/(t_1 - t_0) & k = 0 \text{ (forward, first order)} \\[1ex]
(P_N - P_{N-1})/(t_N - t_{N-1}) & k = N \text{ (backward, first order)}
\end{cases}
```

```math
{}-R_g^{\text{dn}} h_k\,u_{g,k} - \text{SD}_g^{\text{ramp}} w_{g,k}
\;\le\; h_k\,P'(t_k) \;\le\;
R_g^{\text{up}} h_k\,u_{g,k} + \text{SU}_g^{\text{ramp}} v_{g,k}
\;(+\,\text{SU}_g^{\text{ramp}} c_{k+1} h_k\, v_{g,k+1})
```

written scaled by $h_k = h_-$ ($h_+$ at the first node); the last term
is the start allowance of the next interval, whose slope enters the
stencil with weight $c_{k+1}$.  With `ramp_wrap = true` (or a cyclic
stage) the end nodes use the central formula with the neighbour across
the period end ($t \pm$ `period_hours`).  The central formula is exact for
quadratic $P(t)$; the first-order end differences do not use the
stage's `initial_power`.  This discretisation is PROVISIONAL, pending
the reference paper of the Chebyshev sampling method.

#### C6 — Minimum Up/Down Time (Optional)

When $T_g^{\text{up}} > 0$, for each period $p$ let $\mathcal{Q}(p)$
be the set of periods covering the next $T_g^{\text{up}}$ hours:

```math
\begin{aligned}
\sum_{q \in \mathcal{Q}(p)} v_{g,s,t,q} \;-\; u_{g,s,t,p} \;\leq\; 0
\qquad \forall \; g,\; s,t,p \qquad \text{(C65)}
\end{aligned}
```
<!-- source: source/commitment_lp.cpp:562-618 -->

Symmetrically for minimum down time with $w$ and $1-u$.
<!-- source: source/commitment_lp.cpp:626-681 -->

**By start type.**  With `hot_min_up_time`, `warm_min_up_time`,
`cold_min_up_time` ($`k \in \{h, w, c\}`$), the type variables
$y^k$ of the start-up tiers ($`v = y^h + y^w + y^c`$) and $D_{q,p}$ the
hours from the start of period $q$ to the start of $p$:

```math
\begin{aligned}
\sum_{k} \sum_{q \le p:\, D_{q,p} < T_g^{\text{up},k}} y^{k}_{g,s,t,q}
  &\;\leq\; u_{g,s,t,p} && \text{(C65k)} \\
y^{h}_{p} \leq \sum_{q:\, D_{q,p} < T^{\text{hot}}} w_q, \qquad
y^{w}_{p} &\leq \sum_{q:\, T^{\text{hot}} \leq D_{q,p} < T^{\text{cold}}} w_q \\
y^{w}_{p} + y^{c}_{p} + \sum_{q \in Q} w_q &\;\leq\; 1
  && Q \subseteq \{q: D_{q,p} < T^{\text{hot}}\} \\
y^{c}_{p} + \sum_{q \in Q} w_q &\;\leq\; 1
  && Q \subseteq \{q: T^{\text{hot}} \leq D_{q,p} < T^{\text{cold}}\}
\end{aligned}
```

The sets $Q$ are runs of periods with at most one stop and together cover
each window.  The last two rows keep a start from being declared colder
than it is; the type is then the true one for any order of the times and
of the start costs.  See
[Unit Commitment §4.5.1](../unit-commitment.md#451-minimum-up-time-by-start-type).
<!-- source: source/commitment_lp.cpp add_min_up_by_type_rows, add_startup_type_guards -->

**Carry-over from before the horizon.**  (C65) acts on in-horizon starts
and stops only.  A unit whose `initial_status` $u_g^{\text{init}}$ has
been held for `initial_hours` $H_g^0$ hours at the horizon start keeps
it while its minimum time is not served:

```math
\begin{aligned}
u_{g,s,t,p} &= 1 && \forall\, p:\ \tau_p < T_g^{\text{up}} - H_g^0
  && (u_g^{\text{init}} = 1) \\
u_{g,s,t,p} &= 0 && \forall\, p:\ \tau_p < T_g^{\text{down}} - H_g^0
  && (u_g^{\text{init}} = 0)
\end{aligned}
\qquad \text{(C65₀)}
```

with $\tau_p$ the start time [h] of period $p$ from the horizon start
(real durations; a period starting inside the window is fixed whole, so
a period partly inside counts as inside).  (C65₀) is a column bound on
$u$ (on the configuration status $y$ of a configuration commitment), set
on the first stage of the horizon and continued over the stages linked by
`commitment_cross_stage`; not re-applied after a phase boundary, not on
cyclic units, and absent when `initial_hours` is unset.  Explicit data
wins: the first period whose `fixed_status`, `must_run`, Generator pmin,
capacity, $P^{\max} < P^{\min}$ or first-block ramp from `initial_power`
contradicts (C65₀) ends the window (warned), so (C65₀) never makes the LP
infeasible.  `LineCommitment` applies the same bound on its breaker
status $u_l$ (first stage, with its $v$ / $w$ columns).
<!-- source: source/commitment_lp.cpp (carry_conflict, carry_in_hours) -->

#### Costs

The objective contribution of a committed unit is:

```math
\omega_{s,t,b}\,\Bigl[
  \text{NL}_g \cdot T_p \cdot u_{g,s,t,p}
  \;+\; \text{SU}_g \cdot v_{g,s,t,p}
  \;+\; \text{SD}_g \cdot w_{g,s,t,p}
\Bigr]
```

(no-load cost scales with period duration $T_p$; startup/shutdown are
per-event).
<!-- source: source/commitment_lp.cpp:216-267 -->

**Operation wear adders** (SSCC maintenance signal; every term is off by
default).  They let the wear cost act on dispatch and expansion, not only
on reserve:

```math
\omega_{s,t}\,\text{SW}_g\,v_{g,s,t,p}
\;+\; \sum_{b \in p} \omega_{s,t,b}\,\Bigl[
  a_g\,u_{g,s,t,p} + b_g\,\bigl(p_{g,s,t,b} - \underline{P}_g\,u_{g,s,t,p}\bigr)
\Bigr]
```

Here $\omega_{s,t}$ has no block duration (a per-event cost) and
$\omega_{s,t,b}$ includes it.  The three parameters are:

- $\text{SW}_g$ = `startup_wear_cost` [\$/start].  It is added to the
  startup column apart from $\text{SU}_g$, and also with hot / warm /
  cold tiers.
- $a_g$ = `wear_hour_cost` [\$/h], the wear of one committed hour.
- $b_g$ = `wear_load_cost` [\$/MWh] above the committed floor
  $\underline{P}_g$.  $b_g$ may be negative: wear then falls with load,
  a low-load penalty.  For example,
  $`b_g = -a_g/(\overline{P}_g - \underline{P}_g)`$ charges $a_g$ at
  Pmin and nothing at Pmax.

Validation requires $\text{SW}_g \ge 0$, $a_g \ge 0$ and
$`a_g + b_g(\overline{P}_g - \underline{P}_g) \ge 0`$, with
$\overline{P}_g$ the generator column's upper bound (the expanded
bound with capacity expansion).  The hourly wear is therefore
non-negative on the whole operating range.  The terms are linear, so
they hold unchanged for a relaxed $u$.  They also apply on
non-chronological stages, but only the hourly terms there: the block
formulation has no startup column.  The costs are written as
`Commitment/startup_wear_cost_sol` ($`\text{SW}_g\,v`$, \$ per start)
and `Commitment/operation_wear_cost_sol`
($`a_g u + b_g(p - \underline{P}_g u)`$, \$/h).

#### Pricing of a Unit-Commitment MIP (`pricing_mode`)

A MIP has no duals, so the nodal prices $\lambda_{n,s,t,b}$ (bus balance
duals, §5.1) of a UC run come from an LP derived from the solved MIP.
The dispatch (primal) is the polished MIP solution in every mode; only
the LP that supplies the duals changes.  Let $\hat x$ be the MIP
incumbent and $\mathcal{I}$ the integer columns (the status $u$ of every
non-relaxed commitment, plus $v, w$ on units with ramp rows; otherwise
$v, w$ are continuous and made binary by C1/C2).

| `pricing_mode` | Pricing LP | Integer columns |
|---|---|---|
| `fixed` (default) | the polish LP | $x_i = \hat x_i$ for all $i \in \mathcal{I}$ |
| `relaxed` | LP relaxation of the full MIP | $x_i$ continuous within its bounds for all $i \in \mathcal{I}$ |
| `fast_start` | fixed, except fast-start units | $u_g \in [0,1]$ for $g \in \mathcal{F}$; $x_i = \hat x_i$ otherwise |

**`fixed`** gives $\lambda = c_g - \mu^{\text{pmin}}_g$ for a committed
unit at its minimum: a unit kept on for reliability or by a min-up time
then sets a price *below* its own cost, which on CEN can be negative.
**`relaxed`** (convex-hull-like pricing) lets the start-up and no-load
costs of the committed units enter $\lambda$ through the relaxed $u$; it
minimises uplift in practice, but its prices depend on how tight the
formulation is.  **`fast_start`** (PJM / NYISO practice) relaxes only
the units that can be started and stopped within the pricing interval,
so a peaker committed at $P^{\min}$ prices at its average cost
$c_g + (\text{SU}_g + \text{NL}_g T)/(P^{\min}_g T)$ while slow units
stay fixed.

A commitment $g$ is fast-start ($g \in \mathcal{F}$) when
`Commitment.fast_start` is `true`; when it is unset, by the auto rule

```math
T^{\text{up}}_g \le H \;\wedge\; T^{\text{down}}_g \le H,
\qquad H = \texttt{fast_start_max_hours}\ (\text{default } 1\,\text{h}),
```

with an unset min up / down counting as 0.  gtopt has no start-up-time
field, so the rule uses min up / down only.  Relaxed commitments are
never registered (they have no integer columns).

Algorithm (per (scene, phase), after the MIP and before the polish):
clone the solved MIP, pin $x_i = \operatorname{round}(\hat x_i)$ for the
columns kept fixed, relax integrality, re-solve.  The polish then fixes
all integers and re-solves as usual, and the pricing LP's row duals and
reduced costs replace the polish duals in the solution.  If the pricing
LP is not optimal (infeasible, unbounded, or the polish failed) a
warning is logged and the `fixed` duals are kept (*fallback*).  Each
(scene, phase) with integer columns writes one row of `pricing.csv`
(`pricing_mode, applied_mode, fallback, attempted, relaxed_columns,
pinned_columns, status, reason`).  The SDDP simulation pass applies the
same step around its integer fix.
<!-- source: source/linear_interface_solve.cpp (solve_pricing_lp,
install_pricing_duals), source/system_lp.cpp (SystemLP::resolve),
source/commitment_lp.cpp (fast_start registration) -->

<!-- markdownlint-disable MD013 -->
**Uplift.** With price $\lambda$ at the unit's bus, the unit's profit
over the horizon is
$\pi_g = \sum_t \bigl[(\lambda_t - c\_{g,t}) p\_{g,t} - \text{NL}\_g u\_{g,t}\bigr] T_t - \text{SU}\_g v\_{g,t} - \text{SD}\_g w\_{g,t}$.
The make-whole payment is $\text{MWP}\_g = \max(0, -\pi_g)$ and the
lost-opportunity cost is
$\text{LOC}\_g = \max(0, \pi^\*\_g - (\pi_g + \text{MWP}\_g))$, where
$\pi^\*\_g$ is the profit of the unit's price-taking self-schedule at
$\lambda$ (single-unit DP with its min up / down, pmin / pmax and
commitment costs; ramps ignored).  Total uplift
$\sum_g \text{MWP}\_g + \text{LOC}\_g$ is the criterion for comparing
pricing modes: the lower it is, the better the prices support the
dispatch (`scripts/gtopt_pricing_uplift`).
<!-- markdownlint-enable MD013 -->

### 5.15 bis Power-Based Unit Commitment (`uc_formulation = "power_based"`)

With `model_options.uc_formulation = "power_based"` (or per unit,
`Commitment.uc_formulation`) a committed unit on a chronological
**block** stage is scheduled by its instantaneous power at the block
boundaries [Morales-España, Gentile & Ramos, OR Spectrum 37 (2015)
929–950; Morales-España, Baldick, García-González & Ramos, IEEE Trans.
Sustain. Energy 7(2) (2016) 614–624].  The default `"energy_block"`
keeps C2–C5 above unchanged.

Blocks $b = 1..B$ have real durations $\Delta_b$ and boundaries $\tau_b$
(end of block $b$).  The commitment variables stay on the unit's
commitment grid (§8 of `docs/unit-commitment.md`: per block, or
`commitment_period` cells or `Block.commitment_cell` labels; a stage with
blocks shorter than 1 h otherwise defaults to a 1 h grid), so a finer power grid
adds no binaries.  Block $b$ lies
in period $k(b)$; $E_b = 1$ if $\tau_b$ ends a period (next period
$k^+$), $F_b = 1$ if block $b$ starts one; $T_k$ is the start of period
$k$.  New columns per boundary: $p_b \ge 0$ (power above minimum) and
$\hat p_b$ (total power, output `Commitment/power`).

```math
\begin{aligned}
&\hat p_b = \underline P_b\,u_{k(b)}
  {}+ E_b\bigl(\beta_b\,v_{k^+} - (\underline P_b - \delta_b)\,w_{k^+}\bigr)
  {}+ p_b
  {}+ \textstyle\sum_s f^{SU}(T_s - \tau_b)\,v_s
  {}+ \sum_d f^{SD}(\tau_b - T_d)\,w_d
  && \text{(PB1)}\\
&g_b = \tfrac12\,(\hat p_{b-1} + \hat p_b)
  && \text{(PB2)}\\
&p_b + \textstyle\sum_i r^{+}_{i,b} \le (\overline P_b - \underline P_b) u_{k(b)}
  {}- E_b \bigl(\overline P_b - \underline P_b - (SD_b - \delta_b)\bigr) w_{k^+}
  {}+ E_b (SU_{b+1} - \beta_b) v_{k^+}
  && \text{(PB3)}\\
&p_b - \textstyle\sum_i r^{-}_{i,b} \ge 0
  && \text{(PB4)}\\
&p_b - p_{b-1} + \textstyle\sum_i r^{+}_{i,b} \le RU\,\Delta_b\,u_{k(b)}
  {}+ E_b (SU_{b+1} - \beta_b) v_{k^+}
  && \text{(PB5)}\\
&p_{b-1} - p_b + \textstyle\sum_i r^{-}_{i,b} \le RD\,\Delta_b\,u_{k(b)}
  {}+ F_b (SD_{b-1} - \delta_{b-1}) w_{k(b)}
  && \text{(PB6)}
\end{aligned}
```

**Start-up / shut-down levels with time-varying limits.**  A start-up at
$\tau_b$ ($v_{k^+} = 1$) reaches the minimum of the **starting** block
$b+1$, and a shut-down at $\tau_b$ ($w_{k^+} = 1$) leaves from the minimum
of the **stopping** block $b$, each capped by the availability of the
adjacent off block (wrapped on cyclic stages):

```math
\beta_b = \min\bigl(\underline P_{b+1},\ \overline P_b^{+}\bigr),
\qquad
\delta_b = \min\bigl(\underline P_b,\ \overline P_{b+1}^{+}\bigr),
\qquad x^{+} = \max(x, 0),
```

and $SU_{b+1}$ / $SD_b$ are the capabilities of those blocks.  A unit
unavailable in the off block ($\overline P = 0$, a maintenance or a
pmax-zero hour) therefore starts from (stops at) zero power exactly at
the boundary instead of ramping through the unavailable block, whose
boundary power is bounded by $\overline P_b$ and whose energy is bounded
by $g_b \le \overline P_b$.  For constant limits
$\beta_b = \delta_b = \underline P$ and PB1–PB7 are the published rows;
$\beta_b$ only differs where the old start-up level made the start
infeasible, and a lower $\delta_b$ only enlarges the shut-down range, so
every solution feasible before stays feasible.  The initial boundary
$\tau_0$ of a non-cyclic stage keeps $\underline P_1$ (block 0 has no
known availability).  Battery discharge commitments (synthetic
`uc_<bat>_gen` and explicit `battery` + `mode = "discharge"`) always use
the energy-block rows: an inverter steps 0 → full output within a block,
which the trapezoid PB2 forbids; an explicit `power_based` on a battery
commitment is a validation error.

When period $k$ is the single block $b$, a one-block outage passes
through $\delta_{b-1}$ and $\beta_b$ ($\underline P$ for constant
limits; a deliberate tightening of the published model,
always on; redundant in every other state):

```math
\begin{aligned}
&p_b + (SU_{b+1} - \beta_b)\,w_k - (\overline P_b - \underline P_b)\,u_k
  \le SU_{b+1} - \beta_b && \text{(PB7a)}\\
&p_{b-1} - (\overline P_{b-1} - \underline P_{b-1})(u_{k-1} - w_k)
  {}+ (SD_{b-1} - \delta_{b-1})\,v_{k^+} \le SD_{b-1} - \delta_{b-1}
  && \text{(PB7b)}
\end{aligned}
```

$f^{SU}(\delta)$ / $f^{SD}(\delta)$ are the piecewise-linear start-up /
shut-down trajectories (`startup_trajectory`, `shutdown_trajectory`,
sampled every `trajectory_step` hours, $f(0) = \underline P$, zero
beyond the trajectory, only $\delta > 0$ written); a unit with a
trajectory uses $SU = \underline P$ ($SD = \underline P$).  $g_b$ is the
generator's existing generation column, so the bus balance, energy and
fuel costs, emissions, hydro turbine flows and storage charging all use
the trapezoid energy, including the trajectory energy; the bus balance
stays an energy balance per block (the instantaneous power balance at
the boundaries is out of scope).  $\hat p_0$ uses $u_0$ =
`initial_status` and is fixed to the initial power when it is known
(else free within PB1 / PB3); cyclic stages identify boundary 0
with boundary $B$.
PB3–PB7 replace C2–C5 and the u-gated reserve headroom rows of §5.9
(which keep only $r \le \overline P u$ and
$r^- \le (\overline P - \underline P) u$); C1, C3, C6 and the start-cost tiers
are unchanged.
Point-sampled stages and expandable generators keep the energy-block
rows (warning).
<!-- source: source/commitment_power_based.cpp, source/commitment_lp.cpp
(add_power_based) -->

### 5.15 ter Configuration Commitment (`Commitment.members`)

A *configuration commitment* gives several generators
$k \in \mathcal{K}_c$ — typically the fuel or contract variants of one
physical unit, which PLEXOS models as separate generators (e.g.
`NEHUENCO_1_TG_DIE`, `_GNL_A`, `_GNL_B`) — ONE integer status.  The unit
is either off or on burning one fuel mix; a fuel switch while on is no
start.

The configuration owns the status $y\_{c,s,t,p}$, the transitions
$v\_{c,s,t,p}$, $w\_{c,s,t,p}$ and every row of §5.15 (C1 logic,
exclusion, min up / down, start counts and tiers, start / shutdown /
no-load costs, initial state, commitment grid), written on $y$ in place
of $u$.  The gated column of C2, the ramps and the wear terms is the
configuration output

```math
P_{c,s,t,b} \;=\; \sum_{k \in \mathcal{K}_c} p_{k,s,t,b},
\qquad 0 \le P_{c,s,t,b} \le \max_{k} \bar P_k
```

(one column and one equality row `aggregate` per block), so the
configuration-level `pmin`, `ramp_up` / `ramp_down`, `startup_ramp` /
`shutdown_ramp` and `initial_power` act on the unit's total output.

Each member $k$ gets a **continuous** share $u\_{k,s,t,b} \in [0, 1]$
per block and its own committed band:

```math
\begin{aligned}
\sum_{k \in \mathcal{K}_c} u_{k,s,t,b} &= y_{c,s,t,p(b)}
  && \text{(member share)} \\
\underline{P}_k \, u_{k,s,t,b} \;\le\; p_{k,s,t,b}
  &\le \bar P_k \, u_{k,s,t,b}
  && \text{(gen lower / gen upper of member } k)
\end{aligned}
```

$\underline{P}\_k$ is `CommitmentMember.pmin` (unset: the column's lower
bound), never `Generator.pmin` (the always-on floor).  The integrality
lives on $y$ only; with $y \in \lbrace 0,1\rbrace$ the members' outputs span the
convex hull of the variants' bands (a fuel mix), and
$\sum\_k u\_k = y \le 1$ forbids two variants on at once.  The member
no-load cost $c^{\text{nl}}\_k$ is charged on $u\_k$
($c^{\text{nl}}\_k u\_{k,b} \Delta\_b$) in addition to the
configuration's no-load cost on $y$.

The member shares are the `Commitment` status columns of the member
elements (named `CommitmentMember.name`, default
`"<configuration>:<generator>"`), so reserve gating, inertia
($H\_k u\_k$, `ReserveZone.inertia_term = "commitment"`), plant
exclusivity rows ($\sum\_k u\_k \le 1$) and user constraints
(`commitment("<member>").status`) read $u\_k$ unchanged.

**Start cost.**  `startup_cost_mode = "configuration"` (default): the
configuration's `startup_cost` (or tiers) on $v$, one value whatever
the fuel.  `startup_cost_mode = "member"`: in addition each member pays
its `CommitmentMember.startup_cost` $c^{\text{su}}\_k$ on

```math
\begin{aligned}
s_{k,s,t,p} &\ge u_{k,s,t,b_0(p)} + v_{c,s,t,p} - 1, \\
s_{k,s,t,p} &\le u_{k,s,t,b_0(p)}, \qquad
s_{k,s,t,p} \le v_{c,s,t,p}, \qquad s_{k,s,t,p} \in [0, 1]
\end{aligned}
```

at the first block $b\_0(p)$ of each period (column and lower row
`member_startup`, upper rows `member_startup_u` / `member_startup_v`).
With $v$ binary and $u\_k \in [0, 1]$ this is exact, $s\_k = u\_k v$:
$s\_k = u\_k$ at a start and $0$ otherwise, so a start on a fuel mix
pays $\sum\_k c^{\text{su}}\_k u\_k$ and a fuel switch while on
($v = 0$) pays nothing.  The member start exists in member mode even
with a zero member cost: it is the member's
`commitment("<member>").startup` in user constraints, a start of the
unit in that fuel (constant over the blocks of the period, like $v$).
In the default mode a member has no `startup` / `shutdown`; the
configuration's `startup` / `shutdown` ($v$, $w$) are the unit's.

A configuration rejects `noload_fuel`, `uc_formulation = "power_based"`
and start-up / shut-down trajectories (they describe one generator).
<!-- source: source/commitment_lp.cpp (add_aggregate_cols,
add_member_to_lp, add_member_coupling) -->

**Machine commitment (`Commitment.status_sum`).**  Let $\mathcal{S}\_m$ be
the commitments (plain, configurations or configuration members) that use
a machine $m$, a gas or steam turbine of a combined cycle, with weights
$a\_{mc} > 0$.  The status of $m$ is their sum:

```math
u_{m,s,t,b} \;=\; \sum_{c \in \mathcal{S}_m} a_{mc}\, u_{c,s,t,b}
\qquad \text{(row status sum)}
```

and $m$ owns the transitions $v\_m$, $w\_m$ and the rows and costs of
§5.15 on $u\_m$: C1 logic, minimum up / down times, start counts and
tiers, start, shutdown and no-load costs, initial state.  It has no output,
so there is no C2 row and no ramp.  From C1,
$v\_m - w\_m = \sum\_c a\_{mc} (u\_{c,b} - u\_{c,b-1})$: a change
between two configurations of $\mathcal{S}\_m$ gives $v\_m = w\_m = 0$,
and a start of the machine is counted once.  With $a\_{mc} = 1$,
$u\_m \le 1$ is the exclusivity of the configurations.  $u\_m$ is binary
like any other status: the shares of configuration members are continuous,
and only their sum over a whole configuration is integral.  A term that is
out of service in a block counts as 0; blocks that use the same columns as
the previous block share its row.  This is the component view of
configuration-based combined-cycle models (energy by configuration, start
data by machine) [[Liu2009]](https://doi.org/10.1109/TPWRS.2009.2016501),
[[Morales-Espana2016]](https://doi.org/10.1109/TPWRS.2015.2425833).
<!-- source: source/commitment_lp.cpp (add_status_sum_rows) -->

### 5.16 Commitment on Non-Chronological Stages (Block Formulation)

The formulation of §5.15 needs ordered blocks.  On a stage with
`"chronological": false` (load-duration / representative blocks) a
`Commitment` builds the **block formulation** instead: one status
variable per block, no startup / shutdown variables, no logic,
exclusion, ramp or min up/down rows.

```math
\begin{aligned}
u_{g,s,t,b} &\in \{0,1\} \\
p_{g,s,t,b} - \overline{P}_{g,t,b}\,u_{g,s,t,b} &\le 0 \\
p_{g,s,t,b} - \underline{P}^{c}_{g,t,b}\,u_{g,s,t,b} &\ge 0
\qquad \forall \; g \in \mathcal{UC},\; s,t,b
\end{aligned}
```

with the no-load cost
$`\sum_{b} \pi_{s}\,\delta_{t}\,c^{\text{nl}}_{g}\,\Delta_b\,u_{g,s,t,b}`$
in the objective (same
probability / discount factors as §5.15; `noload_fuel` adds
$\texttt{noload\_fuel}\cdot u$ to the fuel and emission balances as there).
<!-- source: source/commitment_lp.cpp (add_to_lp, `chronological`) -->

$\underline{P}^{c}$ is the same `Commitment.pmin` (per stage and block)
as in the chronological formulation, and `Generator.pmin` stays an
always-on floor on the generation column in both.  `relax`, `must_run`
and `fixed_status` apply as in §5.15; startup / shutdown costs, ramps,
min up/down times, start tiers / counts and `commitment_period` need
chronology and are ignored on such a stage (one info note per element).  Reserve
gating (§5.9) and inertia (§5.17) use the same rows
in both formulations; on a chronological stage with one period per
block and no startup / shutdown / ramp / min up-down data the two give
the same optimum.

The deprecated `simple_commitment_array` is read as plain
`Commitment`s: `dispatch_pmin` becomes `pmin`, and the generator's own
`pmin` — which the legacy element made conditional — moves onto the
commitment (`System::fold_legacy_simple_commitments`).

### 5.17 Inertia Zone and Provision

Mirroring the reserve-zone formulation (§5.9), GTOpt models
**synchronous inertia** as two coupled elements: `InertiaZone`
($z \in \mathcal{IZ}$) defines a per-block inertia requirement
$\overline{R}_{z,t,b}^{H}$ in MWs, and `InertiaProvision`
($p \in \mathcal{IP}$) links a generator's MW production to a fraction
of this MWs requirement.

#### Zone Requirement (InertiaZone)

With a shortage cost $c^{H}\_{z,t,b}$ (`InertiaZone.cost`, fallback
`model_options.reserve_shortage_cost`) a served-requirement column
$\rho^{H}\_{z,s,t,b} \in [0, \overline{R}^{H}\_{z,t,b}]$ with objective
coefficient $-c^{H}\epsilon\_{s,t,b}$ enters the requirement row with
coefficient $-1$; InertiaProvisions (and commitment-dependent
`requirement_credits`) add their contributions to the same row:

```math
\begin{aligned}
\sum_{p \in \mathcal{P}_z} \Phi_{p,t}\,r_{p,s,t,b}^{H} \;-\; \rho_{z,s,t,b}^{H} \;\geq\; 0
\qquad \forall \; z \in \mathcal{IZ},\; s,t,b
\end{aligned}
```
<!-- source: source/inertia_zone_lp.cpp (add_requirement) -->
<!-- source: source/inertia_provision_lp.cpp:175-191 (factor injection) -->

With the shortage $q^{H} = \overline{R}^{H} - \rho^{H} \geq 0$ this is
$\sum_p \Phi_{p,t} r^{H} + q^{H} \geq \overline{R}^{H}$ priced at
$`c^{H}\epsilon\,q^{H}`$: as for reserves (§5.9), the constant
$`+c^{H}\epsilon\,\overline{R}^{H}`$ is added to the LP-external objective
constant, so a met requirement contributes $0$ to the reported objective
and only the unmet inertia is charged; the LP and its duals are unchanged.
Without a cost the requirement is hard: no column, and
$\overline{R}^{H}$ is the row RHS.

#### Provision Coupling (InertiaProvision)

Each provision creates a column $r_{p,s,t,b}^{H}$ with upper bound
`provision_max` (falling back to the unit's committed minimum stable
level $\underline{P}^{c}_{g,t,b}$ when unset, else to its
$\overline{P}_g$) and an explicit cost.  $\underline{P}^{c}$ is read
from the unit's commitment element when it has one (see Provision
Factor below), since the converters put the committed floor there and
leave the generation column's lower bound at 0; without a commitment it
is `Generator.pmin`:

```math
\begin{aligned}
0 \;\leq\; r_{p,s,t,b}^{H} \;\leq\; \overline{R}_{p,t,b}^{H}
\qquad \forall \; p \in \mathcal{IP},\; s,t,b
\end{aligned}
```
<!-- source: source/inertia_provision_lp.cpp:143-159 -->

A **downward coupling** row ties the generator output to the reserved
MW:

```math
\begin{aligned}
p_{g,s,t,b} \;-\; r_{p,s,t,b}^{H} \;\geq\; 0
\qquad \forall \; p \in \mathcal{IP},\; s,t,b
\end{aligned}
```
<!-- source: source/inertia_provision_lp.cpp:161-173 -->

#### Provision Factor

$r_{p,s,t,b}^{H}$ is in MW; the zone requirement in MWs. The
conversion factor

```math
\Phi_{p,t} \;=\; \begin{cases}
\text{provision_factor}_{p,t} & \text{(explicit schedule)} \\[2pt]
H_p \cdot S_p / \underline{P}^{c}_{g,t,b} & \text{if } H_p,\,S_p \text{ set and } \underline{P}^{c}_{g,t,b} > 0 \\[2pt]
H_p \cdot S_p / \overline{P}_{g,t,b} & \text{if } H_p,\,S_p \text{ set and } \underline{P}^{c}_{g,t,b} = 0 \\[2pt]
1 & \text{otherwise}
\end{cases}
```

is injected as the coefficient on $r_{p,s,t,b}^{H}$ in every linked
zone's requirement row.  $\underline{P}^{c}_{g,t,b}$ is the unit's
committed minimum: $\max(\underline{P}_g, \texttt{Commitment.pmin})$ with
a `Commitment`, else $\underline{P}_g$ —
read from the input, not from the generation column bound.  The default
`provision_max` is $\underline{P}^{c}$ (or $\overline{P}$ when it is 0).
<!-- source: source/inertia_provision_lp.cpp:127-138,175-191 -->

#### Commitment-Dependent Relief (`requirement_credits`)

A zone requirement can be relieved when enough units of a set
$\mathcal{G}_j$ are committed.  Each credit $j$ (relief $c_j$ MWs, unit
count $k_j$) adds a selector $y_j \in [0, 1]$:

```math
\sum_p \Phi_p\, r^{H}_p + \sum_j c_j\, y_j \;\ge\; \overline{R}^{H},
\qquad
k_j\, y_j \;\le\; \sum_{g \in \mathcal{G}_j} u_g
```

with $u_g$ the Commitment status.  This is the
PLEXOS PCP form (2026-11-07): `InertiaNRMin_D` = Σ H·units + 2 900·y ≥
14 900 (day hours), `InertiaCommitGuacolda2` = Σ units(Guacolda) − 3 y
≥ 0, with `InertiaGuacolda2` ∈ [0, 1] **continuous**; until 2025-11-15
it was 13 400 with credits 3 900 (2 units) and 2 000 (3 units).

- `integer: false` (default, = PLEXOS): the effective requirement is
  $\overline{R}^H - \sum_j c_j \min(1, n_j/k_j)$, i.e.
  $\max(\overline{R}^H - c_j n_j/k_j,\ \overline{R}^H - c_j)$ per
  credit.  This is convex and decreasing in $n_j$, so an LP represents
  it exactly, but at integer $n$ below $k_j$ it is a partial (linear)
  relief, not a step.
- `integer: true`: $y_j$ binary, an exact step (relief only when
  $n_j \ge k_j$).  The 13 400 / 9 500 / 7 500 MWs staircase for
  0–1 / 2–3 / ≥ 4 units is two binary credits {2, 3 900} and
  {4, 2 000}.  A staircase is not convex in $n$ (slopes 0, −3 900, 0,
  −2 000), so no max-of-lines form in $n$ is exact; its convex hull
  (lines through (0, 13 400), (2, 9 500), (4, 7 500)) is a valid LP
  relaxation only.
- When none of the credit's generators has a status column in the
  (scenario, stage) the credit is dropped and the exogenous
  `requirement` applies.

Test (`test_reserve_dynamic_requirement.cpp`, 3 must-run units, credits
{2, 3 900}, {4, 2 000}): inertia bought = 9 500 (binary), 8 000
(continuous: 3 900 + 2 000·3/4 relief), 13 400 (no commitment).

### 5.18 Energy Carriers (Thermal, Hydrogen, Ammonia)

Thermal energy (`ThermalNode`, `ThermalStorage`), hydrogen
(`HydrogenNode`, `HydrogenStorage`, `HydrogenDemand`) and ammonia
(`AmmoniaNode`, `AmmoniaStorage`) are separate energy carriers measured
in MWh (LHV for the chemical carriers).  The three node types are the
same element on different carriers, $n \in \mathcal{CN}$: one equality
balance row per block, $+1$ for injections and $-1$ for withdrawals,
like a bus.  A `CarrierConverter` $c \in \mathcal{CC}$ links any two
nodes of the declared carriers (`from_carrier`, `to_carrier`; a bus for
`Electric`): electrolyser (electric → H₂), fuel cell (H₂ → electric),
Haber–Bosch (H₂ → NH₃), cracker (NH₃ → H₂), e-boiler (electric →
thermal), CSP power block (thermal → electric).  A carrier storage
$k \in \mathcal{CS}$ is the storage model of §5.7 (`StorageLP`, flow
conversion rate 1, efficiencies `input_efficiency` /
`output_efficiency`, default 1) whose charge $d^{\text{in}}_k$ and
discharge $d^{\text{out}}_k$ columns enter its node with $-1$ / $+1$.
[Storage and water values](../storage-and-water-values.md) describes
the state handling.

In the hydrogen case: a `HydrogenNode` $n$ has one equality balance row
per block; a `CarrierConverter` $c$ (electrolyser) withdraws electric
power $x\_{c,s,t,b}$ [MW$\_e$] from its bus and injects
$`\eta_{c,t,b}\, x_{c,s,t,b}`$ into the node; a `HydrogenStorage`
behaves like a battery on the node; a `HydrogenDemand` $h$ withdraws
$q\_{h,s,t,b}$ [MW$\_{\text{LHV}}$].

Unlike a `Battery` (daily cycle, closed $e_{\text{fin}} = e_{\text{ini}}$
per stage by default), `HydrogenStorage` and `ThermalStorage` default to
`use_state_variable = true`, like `AmmoniaStorage` and `Reservoir`: the
stored energy is carried across stages and phases, and the only terminal
condition is $e_{s,T,\text{last}} \ge e_{\text{fin}}$.  Setting
`use_state_variable = false` restores the closed-cycle row
$e_{s,t,\text{last}} = e_{s,t,\text{ini}}$ on every stage.

#### Node Balance

```math
\sum_{c \to n} \eta_{c,t,b}\, x_{c,s,t,b}
\;+\; \sum_{k \in n} \left(d^{out}_{k,s,t,b} - d^{in}_{k,s,t,b}\right)
\;-\; \sum_{c \leftarrow n} x_{c,s,t,b}
\;-\; \sum_{h \in n} q_{h,s,t,b} \;=\; 0
\qquad \forall n \in \mathcal{CN}, s, t, b \qquad \text{(C76)}
```

The electrolyser input $x\_{c,s,t,b} \in [0, \bar{X}\_c]$ enters the bus
balance (§5.1) with coefficient $-1$ and carries the operating cost
$`\pi_s \delta_t \Delta_b\, o_{c,t,b}`$ (a negative `ocost` represents a
bid that values the load).  An expandable converter (`expcap` /
`expmod`) adds, per block, the capacity row
$x\_{c,s,t,b} \le \bar{X}^{\text{inst}}\_{c,t}$ (C77) on its installed-capacity
column, as generators do; $\bar{X}\_c$ alone is only the `capmax` bound.
The converter builds nothing in a stage where it, or either endpoint
node, is out of service.
<!-- source: source/carrier_converter_lp.cpp, source/carrier_node_lp.cpp -->

#### Carrier Storage Balance

A carrier storage $k \in \mathcal{CS}$ (`ThermalStorage`,
`HydrogenStorage`, `AmmoniaStorage`) adds, per block, a charge
$`d^{\text{in}}_{k,s,t,b} \ge 0`$, a discharge
$`d^{\text{out}}_{k,s,t,b} \ge 0`$ and the stored energy
$`e_{k,s,t,b}`$ [MWh, LHV for the chemical carriers], with the balance
of §5.7 at flow conversion rate 1:

```math
e_{k,s,t,b} = e_{k,s,t,b-1}\,(1 - \mu^h_k \Delta_b)
\;+\; \eta^{\text{in}}_{k,t,b}\, \Delta_b\, d^{\text{in}}_{k,s,t,b}
\;-\; \frac{\Delta_b}{\eta^{\text{out}}_{k,t,b}}\, d^{\text{out}}_{k,s,t,b}
\qquad \forall\, k \in \mathcal{CS}, s, t, b
```

with $`\mu^h_k = \mu_k / 8760`$ (`annual_standing_loss`),
$`\eta^{\text{in}}`$ / $`\eta^{\text{out}}`$ = `input_efficiency` /
`output_efficiency` (default 1), and
$`\underline{E}_k \le e_{k,s,t,b} \le \min(\overline{E}_k, \bar{C}_{k,t})`$
(`emin`, `emax`, installed capacity when expandable, §5.11).  The
charge and discharge enter the node balance (C76) with $-1$ / $+1$.
They have no bound of their own; the converters and offtakes of the
node limit them.  The three types default to
`use_state_variable = true` and `daily_cycle = false`: the energy is a
state carried across stages and phases.  Nothing is built in a stage
where the storage is out of service, and the node coupling is skipped
when its node is.
<!-- source: source/carrier_storage_lp.cpp, include/gtopt/storage_state_defaults.hpp -->

#### Hydrogen Offtake (`HydrogenDemand`)

$$
\underline{q}_{h,t,b} \le q_{h,s,t,b} \le \bar{q}_{h,t,b}
$$

with objective contribution
$`-\pi_s \delta_t \Delta_b\, p_{h,t,b}\, q_{h,s,t,b}`$ (`price`, default
0).  Optional per-stage energy requirement (production target over
the stage, e.g. the AEMO ISP weekly/monthly hydrogen targets):

```math
\sum_{b \in t} \Delta_b\, q_{h,s,t,b} + \sigma_{h,s,t} \;\ge\; E^{min}_{h,t} \;\;\text{(C78)},
\qquad
\sum_{b \in t} \Delta_b\, q_{h,s,t,b} \;\le\; E^{max}_{h,t}
```

where $\sigma\_{h,s,t} \ge 0$ exists only when `min_energy_cost`
$\kappa\_{h,t} > 0$ and is priced at $\pi_s \delta_t \kappa\_{h,t}$
[\$/MWh$\_{\text{LHV}}$]; otherwise the minimum is hard.  Because the
offtake may fall in any block of the stage, the stage target implicitly
assumes free intra-stage hydrogen storage; use a `HydrogenStorage` plus
a per-block `lmin`/`lmax` profile to model storage explicitly.  The
dual of the $E^{min}$ row is the stage marginal cost of hydrogen
[\$/MWh$\_{\text{LHV}}$].
<!-- source: source/carrier_demand_lp.cpp (template, HydrogenDemand and CommodityDemand) -->

#### Commodities and carrier processes

A `CommodityNode` $n$ (carrier `commodity`: any fuel or energy
service) has one balance row per block, like a bus; `CommodityStorage`
and `CommodityDemand` are the hydrogen storage and demand above on a
commodity node.  A `CarrierProcess` $p$ with modes $m \in M_p$ has
activity columns $a_{p,m,s,t,b} \ge 0$; each flow $f$ (node $n_f$ of
any carrier, ratio $r_f$, mode $m_f$) adds
$`\pm r_f\, a_{p,m_f,s,t,b}`$ to the balance of $n_f$ (inputs $-$,
outputs $+$), and the objective gets
$`\pi_s \delta_t \Delta_b\, c^{var}_{p,t,b} \sum_m a_{p,m,s,t,b}`$.
With a capacity,

```math
\kappa_{p,t,b}\, \gamma_p\, C_{p,t} - \sum_{m \in M_p} a_{p,m,s,t,b} \;\ge\; 0
```

($\kappa \in [0, 1]$ `capacity_factor`, $\gamma > 0$
`capacity_to_activity`; a column bound when the capacity is fixed and
$|M_p| = 1$).  The row is a `≥` row like the Generator and
CarrierConverter capacity rows, so its dual is $\ge 0$: the value of
one more unit of activity rate in block $b$ (it carries
$\pi_s \delta_t \Delta_b$ like a bus dual).
`capmin` raises the lower bound of $C_{p,t}$, and `annual_fixed_cost`
$\Phi$ adds $\pi_s \delta_t H_t \Phi_{p,t} C_{p,t} / 8760$.  With
`lifetime` $L_p$ the capacity recursion of §5.3 drops each build when
it reaches its life:

```math
C_{p,t} = C_{p,t-1} + e_p x_{p,t} + (R_{p,t} - R_{p,t-1})
          - \sum_{s:\; \tau_{t-1} - \tau_s < 8760 L_p \le \tau_t - \tau_s} e_p x_{p,s},
\qquad
K_{p,t} = K_{p,t-1} + e_p h_{p,t} x_{p,t}
          - \sum_{s:\,\dots} e_p h_{p,s} x_{p,s}
```

($K$ the accumulated annuity `capacost`, $h_{p,s}$ the per-hour
annuity of a build of stage $s$, $\tau$ the stage start hour; the age
test carries a relative tolerance of $10^{-9} \cdot 8760 L_p$ h, and
a build and its retirement must fall in the same phase).  With
the stage discount factor at mid-year and an annuity-due
`annual_capcost`, this reproduces the OSeMOSYS capital cost with its
salvage value exactly ([OSeMOSYS mapping](../design/osemosys-mapping.md#3-costs-and-discounting)).

Free disposal: the OSeMOSYS `≥` balances become equalities plus a
zero-cost dump process $d_{n,s,t,b} \ge 0$ per node
($\ldots - d_{n,s,t,b} = 0$).  The dump's reduced cost is the node
dual $\lambda_{n,s,t,b}$, so every node price is $\ge 0$ and $0$ in a
block with surplus — the OSeMOSYS shadow-price semantics
([OSeMOSYS mapping](../design/osemosys-mapping.md#7-duals)).
<!-- source: source/carrier_process_lp.cpp, source/capacity_object_lp.cpp -->

#### Diesel Carrier (`DieselNode`, `DieselTank`, `DieselRoute`, `DieselSupply`, `DieselDemand`, `DieselGeneratorLink`)

Diesel is its own carrier in m³ (flows in m³/h), with the node balance
(C76) of every carrier node.  `DieselTank` is the carrier storage above
in m³.  A route $r$ from node $a$ to node $b$ has one flow per block,

```math
\max(0, \underline{f}_{r,t,b}) \le f_{r,s,t,b} \le \max\bigl(\underline{f}_{r,t,b},
  \min(\bar{f}_{r,t,b}, \bar{C}_{r,t})\bigr),
```

entering node $a$'s balance with $-1$ and node $b$'s with
$`+\eta_{r,t,b}`$ (`efficiency`, default 1), priced
$`\pi_s \delta_t \Delta_b\, c_{r,t,b}`$ (`cost`, freight in \$/m³);
when the route is expandable, $`\bar{C}_{r,t} - f_{r,s,t,b} \ge 0`$
couples it to the installed capacity (§5.11).  This is the simple
transport law (`SimpleTransport`): no row beyond the bound.
`DieselSupply` and `DieselDemand` have the LP of `GasSupply` and
`GasDemand` (§5.19) on a diesel node.  A `DieselGeneratorLink` adds no
column: in block $b$ it subtracts from its node's balance the burn
$`\sum_\ell h_\ell\, x_\ell`$ of generator $g$, with legs
$`h\, p_{g,s,t,b}`$ when the link sets `heat_rate` $h$ [m³/MWh], else
the generator's own fuel curve (scalar `heat_rate`,
`heat_rate_segments`, committed `noload_fuel` $\cdot u$), the same legs
as `Fuel` offtake.  The node dual is the delivered diesel value
[\$/m³] at that node.
<!-- source: source/carrier_link_lp.cpp, source/carrier_supply_lp.cpp, source/carrier_fail_demand_lp.cpp, source/carrier_generator_link_lp.cpp -->

**Ship arrivals** (`DieselSupply.arrivals`, `FuelOilSupply.arrivals`,
`CoalSupply.arrivals`).  The
cargoes $k$ of a supply are input data with size $V_k$, scheduled arrival
$a_k$, unloading rate $u_k$ and per-scenario delay $d_{k,s}$ (or
cancellation).  Per berth and scenario, ships unload one at a time in
order of $a_k + d_{k,s}$: cargo $k$ occupies
$`[\tau_k, \tau_k + V_k/u_k)`$, where $`\tau_k`$ is the later of
$`a_k + d_{k,s}`$ and the end of the previous cargo.  In a block $b$ of start time
$t_b$ and duration $\Delta_b$ overlapped by the cargoes $K_b$ the supply
flow is fixed to the mean injection,

```math
f_{s,t,b} = \frac{1}{\Delta_b} \sum_{k \in K_b} u_k\,
  \bigl|[\tau_k, \tau_k + V_k/u_k) \cap [t_b, t_b + \Delta_b)\bigr|,
```

priced at the cargo price (default the supply cost); outside the windows
the usual bounds apply with $\bar{f}$ defaulting to 0.

**Multi-fuel units** (`Generator.fuel_schedule`).  The declared fuel
$`\phi_{g,t,b} \in \{\text{coal}, \text{diesel}, \text{fuel_oil}, \text{firewood}\}`$ is input data; the
generator link of carrier $c$ contributes its legs in block $b$ only when
$\phi_{g,t,b} = c$.

**Link out of service.**  When the link of carrier $c$, or its node
(every node of a coal blend), is inactive in stage $t$ and $c$ is the
unit's fuel there (no schedule, or $\phi_{g,t,b} = c$), the unit has no
fuel; unless it draws gas from an active `LngTerminal` / `GasTurbine` in
$t$, every such block gets

```math
p_{g,s,t,b} + \sum_\ell x_\ell + \sum u_{g,s,t,b} \le 0
  \qquad (\mathrm{nofuel}),
```

over the burn-leg columns $x_\ell$ and the commitment status columns,
all non-negative: no generation, no commitment.  A unit linked to an
`LngTerminal` that is inactive in $t$ gets the same row
(`LngTerminal.nofuel`) in every block where no other active
`LngTerminal` / `GasTurbine` and no carrier link in service feeds it:
its send-out draw is not written, so it would burn free gas.  A coal
blend node out
of service keeps its draw column, fixed at 0.

#### Fuel oil Carrier (`FuelOilNode`, `FuelOilTank`, `FuelOilRoute`, `FuelOilSupply`, `FuelOilDemand`, `FuelOilGeneratorLink`)

Fuel oil N°6 is its own carrier in m³ (flows in m³/h): it cannot share
tanks (heated storage), trucks (heated / dedicated tankers) or burners
with diesel, so it is a separate carrier, never a fuel-type tag on the
diesel carrier.  `FuelOilNode`, `FuelOilTank`, `FuelOilRoute`,
`FuelOilSupply`, `FuelOilDemand` and `FuelOilGeneratorLink` are the
diesel elements on the fuel-oil carrier; the tank heating energy is a
holding cost in `ecost`.  A dual-fuel unit (diesel + fuel oil) has one
generator link per carrier and declares the active fuel with
`Generator.fuel_schedule`.
<!-- source: source/carrier_link_lp.cpp, source/carrier_supply_lp.cpp, source/carrier_fail_demand_lp.cpp, source/carrier_generator_link_lp.cpp -->

#### Coal Carrier (`CoalGrade`, `CoalNode`, `CoalStockpile`, `CoalRoute`, `CoalSupply`, `CoalDemand`, `CoalGeneratorLink`)

Coal is its own carrier in tonnes (flows in t/h).  A coal node holds one
grade $q$ with heating value $H_q$ [GJ/t], sulfur $S_q$ [p.u.] and
emission factors $e_{q,p}$ [t/t]; `CoalStockpile`, `CoalRoute`,
`CoalSupply` and `CoalDemand` are the diesel elements in tonnes, routes
only between nodes of one grade.  A `CoalGeneratorLink` of generator $g$
over the nodes $N$ (`coal_node` or `blend`) adds per block draw columns
$`t_{n,s,t,b} \ge 0`$ [t/h], each entering its node balance with $-1$,
and the heat row

```math
\sum_{n \in N} w_n\, t_{n,s,t,b} - \sum_\ell h_\ell\, x_\ell = 0,
\qquad w_n = H_{q(n)} \text{ (graded) or } 1 \text{ (one ungraded node)},
```

with legs $`h\,p_{g,s,t,b}`$ (`heat_rate` $h$, GJ/MWh) or the generator's
own fuel curve; its dual is the value of heat at the burner [\$/GJ].
Optional blend rows: $`t_n - \bar\sigma_n \sum_m t_m \le 0`$ and
$`t_n - \underline\sigma_n \sum_m t_m \ge 0`$ (shares),
$`\sum_n (S_{q(n)} - \bar S)\, t_n \le 0`$ (`max_sulfur`),
$`\sum_n (H_{q(n)} - \underline H)\, t_n \ge 0`$ (`min_heating_value`).
Emissions of pollutant $p$ are $`\sum_n e_{q(n),p}\, t_n`$ (grade
factors, else the link `fuel`).
<!-- source: source/coal_generator_link_lp.cpp, source/carrier_supply_lp.cpp -->

**Money and state rules of the fuel carriers.**  A supply cost or cargo
price and a route freight are money: under `objective_mode = emissions`
they enter with coefficient 0 (the fuel emits where it is burnt, through
the `EmissionSource` the generator links synthesize), as `GasSupply.cost`
and the LNG cargo prices do.  A `DieselTank` / `FuelOilTank` /
`CoalStockpile` is an
energy state: its `energy_equivalent_factor` $`\kappa`$ prices the SDDP
elastic slack and the energy scale; unset, validation fills it with the
mean over the generator links of $`1/h_\ell`$ [MWh/m³] (diesel, fuel
oil) or
$`H_{q(n_\ell)}/h_\ell`$ [MWh/t] (coal, graded first node).  A supply,
demand or route whose node is out of service in stage $t$ is not built
(no column; a user-constraint term on it reads 0).
<!-- source: source/carrier_supply_lp.cpp, source/carrier_link_lp.cpp, source/energy_equivalent_factor.cpp -->

#### Thermal-use fuels and useful heat (`FirewoodNode`, `LpgNode`, `KeroseneNode`, their supplies / demands, `FirewoodGeneratorLink`, `ThermalDemand`)

Firewood [t], LPG [t] and kerosene [m³] are carriers with the node,
supply and demand LP of the diesel carrier; a `FirewoodGeneratorLink`
is the diesel generator link on firewood (biomass plants).  Stoves and
heat pumps are `CarrierConverter`s into a `ThermalNode`, where a
`ThermalDemand` withdraws the useful heat $`D^0_{t,b}`$ [MW_th].

**Elastic demand** (optional `elastic` on any carrier demand).  The
reference quantity is the scheduled load $`D^0`$; the demand curve
$`P(D) = P_0 (D/D^0)^{1/E}`$, $E<0$, is cut into steps $k$ of width
$`\sigma_k D^0`$ priced at the curve mid-point (TIMES `COM_STEP`,
`COM_VOC`).  Down steps $`c_k \in [0, \sigma_k D^0]`$ cost
$`\pi_s \delta_t \Delta_b\, p_k`$ and enter the balance with $+1$; up
steps $`x_k \in [0, \sigma^{up}_k D^0]`$ cost
$`-\pi_s \delta_t \Delta_b\, p^{up}_k`$ and enter with $-1$; the rest $`(1-\sum_k \sigma_k) D^0`$
keeps the fail column at `fail_cost` (unset: hard).  The node dual is the
willingness to pay of the marginal step.
<!-- source: source/elastic_demand.cpp, source/carrier_fail_demand_lp.cpp -->

### 5.19 Gas Network (Nodes, Pipes, Compressors, Gas Turbines)

User guide: [Gas network](../gas-network.md).

A steady-state natural-gas transmission network coupled to the power
dispatch, as a pure LP on a **radial** network (fixed flow directions,
$f \ge 0$).  Units: flow [km³/h, standard], pressure $p$ [bar abs],
squared pressure $\varpi = p^2$ [bar²], line pack [km³], gas cost
[\$/km³], heat rate [km³/MWh].  All rows are per block $b$ of stage
$t$ and scenario $s$ (indices dropped below); $\Delta_b$ is the block
duration.  The model follows the radial fast path of the gas-network
study (Weymouth in squared pressure, outer approximation by tangents,
De Wolf & Smeers [[23]](#ref23); compressor fuel after Saldarriaga
[[25]](#ref25)).

| Element | JSON array | Columns | Rows |
|---------|------------|---------|------|
| `GasNode` $n$ | `gas_node_array` | $\varpi_n$ | `balance` |
| `GasSupply` $g$ | `gas_supply_array` | $x_g$ | `volume` |
| `GasDemand` $d$ | `gas_demand_array` | $u_d$ (shedding) | — (balance RHS) |
| `GasPipe` $\ell$ | `gas_pipe_array` | $f\_\ell$ or $f^{in}\_\ell, f^{out}\_\ell, L\_\ell$ (StorageLP `energy`, `eini`, `sini`); $d^\pm\_\ell$ (SLP) | `weymouth` ×N, `linepack_def`, StorageLP `energy_balance` and `efin`, `slp_proximal` |
| `GasCompressor` $c$ | `gas_compressor_array` | $\Psi_c$, $LC_c$, $P^{el}_c$ | `ratio`, `noexpand`, `fuel_plane`, `motor` |
| `GasTurbine` $k$ | `gas_turbine_array` | — (uses the generator's $P_k$) | `pressure_gate`, `derate` |

#### Node Pressure and Balance

```math
\underline{p}_n^2 \le \varpi_n \le \bar{p}_n^2,
\qquad \text{cost } \pi_s\delta_t\Delta_b\, c^{\varpi}_n\, \varpi_n
```

```math
\sum_{g\in n} x_g +
 \sum_{\ell:\,\to n} f^{out}_\ell - \sum_{\ell:\,n\to} f^{in}_\ell +
 \sum_{c:\,\to n} \Psi_c - \sum_{c:\,n\to} (1+\chi_c\gamma^{ff}_c)\Psi_c -
 \sum_{c:\,n\to}^{\text{gas drive}} LC_c -
 \sum_{k\in n} h_k P_k +
 \sum_{\tau:\,n(\tau)=n} \rho^g_\tau r_\tau +
 \sum_{d\in n} u_d
\;=\; \sum_{d\in n} D_d
```

Here $\chi_c = 1$ for `drive: gas` and 0 for an electric drive (whose
suction node supplies only $\Psi_c$); $r_\tau$ is the send-out of an LNG
terminal attached to the node (`LngTerminal.gas_node`, §5.14), converted
by `regas_factor` $\rho^g\_\tau$ [km³/m³].  The dual of the balance row is
the nodal gas price $\lambda_n$ [\$/km³].  $c^{\varpi}\_n$ (`pressure_cost`) is
a tiny *negative*
tie-break (e.g. $-10^{-4}$ \$/(bar² h)): among the LP-optimal
dispatches it selects the highest pressure profile, i.e. the pressures
of the exact Weymouth equation from the sources down.  Supplies
$x_g \in [\underline{x}\_g, \bar{x}\_g]$ cost
$`\pi_s\delta_t\Delta_b\, c_g x_g`$; shedding $u_d \in [0, D_d]$ costs
$`\pi_s\delta_t\Delta_b\, c^{fail}_d u_d`$ (no column when `fail_cost` is
unset: hard load).  A supply with `volume` $V_g$ adds the stage row
$\sum_b \Delta_b x\_{g,b} \le V_g$ (an LNG or pipeline allotment).  A
pipe with `weymouth_mode: none` is a capacity-only arc $0 \le f \le \bar F$
that enters the two balances without any pressure row, such as a
delivery through a parallel system.  With `bidirectional: true` the
same single column is signed, $-\bar F \le f \le \bar F$ ($f > 0$:
$a \to b$, $f < 0$: $b \to a$), so one pipe replaces a forward /
reverse pair (one shared capacity, no circulation, no flow cost to
split into $|f|$).  A carrier converter $v$ with a
gas endpoint at $n$ (`from_carrier` / `to_carrier` = `gas`) adds
$`+\eta_v x_v`$ (to $n$) or $`-x_v`$ (from $n$) to the left-hand side,
$x_v$ being its input column (§ carrier converter); an lng → gas
converter is a regasification with expansion.
<!-- source: source/gas_node_lp.cpp, source/carrier_supply_lp.cpp,
source/carrier_fail_demand_lp.cpp -->

#### Weymouth Pipe (Outer Approximation)

Weymouth in squared pressure, $\varpi_a - \varpi_b = K f|f|$, is
relaxed on a radial network to the convex $\varpi_a - \varpi_b \ge K f^2$ and
replaced by $N$ (`segments`) tangent planes

```math
\varpi_a - \varpi_b - 2 K t_k \bar{f} \;\ge\; -K t_k^2,
\qquad k = 1..N,\quad 0 \le f \le \bar{F}
```

with $\bar f = f$ (steady state) or $\bar f = (f^{in}+f^{out})/2$ (line
pack).  `tangent_layout`:

- `uniform`: $t_k = (2k-1)\bar F/(2N)$ — the line-loss tangent
  placement; the squared-pressure error is at most $K(\bar F/2N)^2$;
- `relative_pressure`: breakpoints uniform in
  $\theta = \arcsin(\sqrt{K} f / P)$, $b_k = (P/\sqrt K)\sin(k\theta_F/N)$,
  $t_k = (b_{k-1}+b_k)/2$ ($P$ = inlet `pmax`), which evens out the
  *relative* outlet-pressure error (denser tangents near capacity).

$K$ [bar²/(km³/h)²] is `weymouth_k`, or the SI Weymouth (Menon [[24]](#ref24)
eq. 2.62)
$K = G T_f L Z / (3.7435\cdot10^{-3} E (T_b/P_b) D^{2.667})^2 \cdot 24000^2/10^4$
from `length` [km], `diameter` [mm], `efficiency`
$E$ (0.92), `gravity` $G$ (0.6), `temperature` $T_f$ (288.15 K) and
`z` (0.9).  The relaxation lets the LP drop more pressure than the flow
needs; on a radial network the solution stays physically realisable
(a regulator at the pipe end), and pressure carries no cost, so there is
no gas-creating arbitrage.
<!-- source: source/gas_pipe_lp.cpp, source/gas_physics.cpp -->

#### Elevation

A pipe climbing from $h_a$ to $h_b$ [m] follows the steady-state gas
equation with gravity (Menon [[24]](#ref24) §2.9):

```math
\varpi_a - e^{s}\varpi_b = K_e\, f|f|,
\qquad
s = \frac{2 g M (h_b - h_a)}{Z R T},
\qquad
K_e = K\,\frac{e^{s}-1}{s}
```

with $`M = G\,M_{air}`$ ($M_{air}$ = 0.028964 kg/mol), $g$ = 9.80665
m/s², $R$ = 8.314 J/(mol K); $K_e \to K$ as $s \to 0$ (a series
branch avoids the division).  Both sides stay linear in $\varpi$: the
tangent rows become
$\varpi_a - e^{s}\varpi_b - 2K_e t_k \bar f \ge -K_e t_k^2$.  An uphill
pipe ($s > 0$) needs a higher inlet pressure for the same flow; downhill
($s < 0$) gravity helps.  $h$ is `GasNode.elevation` (default 0); $G$,
$T$ and $Z$ come from `options.gas_options` (`gas_specific_gravity`
0.6, `gas_temperature` 288.15 K, `compressibility` 0.9), overridable per
pipe (`gravity`, `temperature`, `z`); `elevation_exponent` sets $s$
directly.  At 4000 m (Paso de Jama) $s \approx 0.63$, i.e. the outlet
squared pressure is divided by $e^{s} \approx 1.9$ before friction.

#### Exactness Report

For every pipe and block the output carries the Weymouth gap
$\varpi_a - e^{s}\varpi_b - K_e \bar f|\bar f|$ [bar²]
(`GasPipe/weymouth_gap_sol`) and the outlet-pressure error
$p_b - \sqrt{(\varpi_a - K_e \bar f|\bar f|)/e^{s}}$ [bar]
(`GasPipe/pressure_error_sol`; positive = the LP outlet pressure is
optimistic).  The tangent error alone is at most $K_e(\bar F/2N)^2$; a
larger positive gap means the relaxation is not tight at that pipe (the
LP drops more pressure than the flow needs — harmless on a radial
network unless an upper pressure bound downstream binds, see the Hu &
Ryan benchmark).  A warning is logged when the error exceeds 0.1 bar.

#### Meshed Networks (Linearised Pipes and SLP)

In a loop the flow direction is not known in advance. The equality
$\varpi_a - \varpi_b = K f|f|$ is then non-convex, so the radial tangent
rows do not apply. A pipe with `weymouth_mode: linearized` instead uses a
signed flow $f \in [-\bar F, \bar F]$ and one equality per block,
linearised at a reference flow $f_0$:

```math
\text{secant (default):}\;
\varpi_a - e^{s}\varpi_b = K_e |f_0|\, \bar f,
\qquad
\text{tangent:}\;
\varpi_a - e^{s}\varpi_b = 2K_e|f_0|\,\bar f - K_e f_0|f_0|
```

(`linearization`). Both equal the exact equation at $\bar f = f_0$. The
secant's coefficient $K_e|f_0|$ stays valid when the flow reverses. The
tangent is the Newton step for $f|f|$.  The sign of the flow follows
the sign of $\varpi_a - e^{s}\varpi_b$, so a linearised pipe is
bidirectional by default; `bidirectional: false` restricts it to
$0 \le f \le \bar F$.  A radial pipe stays one-way: its tangent rows
are valid for $f \ge 0$ only, and a free-sign version of
$\varpi_a - \varpi_b = K f|f|$ needs a direction binary per block, so
`bidirectional: true` is rejected there.

The reference flow $f_0$ is `reference_flow` when given. Otherwise it is
`slp_initial_flow`·$\bar F$ (default 0.1), and a warning is logged when
no SLP pass follows.

**Sequential LP.** With `options.gas_options.slp_iterations` $= M > 0$,
each monolithic (scene, phase) solve is followed by up to $M$ passes of
three steps:

1. Update every reference flow:
   $f_0 \leftarrow f_0 + \omega(f - f_0)$, with $|f_0| \ge$
   `slp_min_flow`·$\bar F$. The damping $\omega$ is `slp_damping`
   (default 0.5).
2. Re-issue the rows' coefficients through the standard `update_lp`
   dispatch. This is the same mechanism as reservoir seepage and
   discharge limits, and the LP replay buffer records the writes for
   `low_memory: compress`.
3. Re-solve.

The loop stops when $\max|f - f_0| / \max(|f_0|, f_{min})$ falls below
`slp_tolerance` (default 1e-4). A flow inside $\pm f_{min}$ on both
passes counts as settled, because its sign is degenerate. At the fixed
point $f = f_0$ the row is the exact Weymouth equation.

*On a MIP* (unit commitment) the passes run on the LP with the integer
plan of the last MIP fixed.  That plan was chosen with another $f_0$, so
when the flows settle the integers are released and the MIP is re-solved
at the settled $f_0$; this counts as a pass and has the full solver time
limit.  The loop converges only when the MIP keeps the plan and the
flows.  Such a point need not exist: a unit whose gas does not flow
leaves $f_0$ near 0, where the row understates the pressure drop and the
MIP starts the unit again.  If plan and flows have not settled after $M$
passes, or the MIP stops at a limit, the last dispatch is written and the
run is reported as not proven optimal.

**Proximal term.** When gas costs tie, the LP has several optimal
vertices: the same cost can be met by different splits between sources
or plants. The solver may then alternate between them from pass to pass.
The fixed point is never reached, and the last iterate violates Weymouth
by $K_e (f - f_0)^2$, which was 22 bar on the IEEE-24 + Belgian case. A
proximal row is therefore added to every linearised pipe when
$M > 0$:

```math
\bar f_{\ell,b} - d^+_{\ell,b} + d^-_{\ell,b} = f_{0,\ell,b},
\qquad \text{cost } \rho\,(d^+ + d^-)
```

Here $\rho$ is `slp_proximal_cost` (default $10^{-6}$), and the RHS is
re-issued with $f_0$. Among equal-cost vertices the LP keeps the one
nearest $f_0$, and $d^\pm \to 0$ at the fixed point. A hard trust region
$|f - f_0| \le \Delta$ was rejected: combined with the re-linearised
equalities it can make the LP infeasible.

On a triangle loop, the undamped secant oscillates on the small loop
flow, while $\omega$ = 0.5 converges in about 25 passes. The tangent
form converges in about 4 passes undamped (`test_gas_network_slp.cpp`).
SDDP re-issues the rows at the stored $f_0$ in every forward pass but
does not move $f_0$.

Compressors stay fixed-direction. A `GasCompressor` with
`bidirectional: true` is an open valve: signed flow and
$\varpi_{out} = \varpi_{in}$. It requires `max_ratio` 1 and
`fuel_model: none`. The exactness report applies in both modes.

#### Line Pack

With `linepack: true`, $`L_\ell = c\,(p_a+p_b)/2`$ is linearised at
$p_r$ (`linepack_pressure_ref`, default the mean of the end nodes'
bands) through $p \approx (\varpi + p_r^2)/(2p_r)$:

```math
L_{\ell,b} - \tfrac{c}{4p_r}(\varpi_{a,b}+\varpi_{b,b}) = \tfrac{c\,p_r}{2},
\qquad
L_{\ell,b} - L_{\ell,b-1} - \Delta_b (f^{in}_{\ell,b} - f^{out}_{\ell,b}) = 0,
\qquad
L_{\ell,T} \ge L^{0}_\ell
```

with $L_{\ell,0} = L^0_\ell$ (`linepack_ini`, default from the nodes'
`p_init`) and $c$ [km³/bar] = `linepack_coeff` or the geometric volume
$`\pi D^2 L/4\,/(Z P_b)\cdot(T_b/T)`$ ($T_b$ = 288.15 K, $P_b$ = 1.01325
bar, $T$ the flowing temperature).  The line pack is a stock on the
common storage base (§5.7, `StorageLP`): the middle row is the base's
`energy_balance` with $\eta = 1$, no self-discharge, inflow
$f^{in}$ and outflow $f^{out}$; $L_\ell$ is carried from stage to
stage (the previous stage's last $L_\ell$ starts the next stage) and
across phases as an SDDP state variable (`efin` → `sini`), starts at
the fixed `eini` column $L^0_\ell$, and the cyclic close
$L_{\ell,T} \ge L^0_\ell$ is the base's `efin` row on the horizon's last
stage $T$.  Only `linepack_def` (the pressure relation, first row) is
the pipe's own row; the pack has no bounds of its own (the pressures
bound it).  With `options.gas_options.linepack_cyclic: false` there is
no terminal row, so the pack may be drawn down to the pressure bounds
(multi-day outage studies). The tangent-at-$p_r$
linearisation over-estimates $p$ by
$(p-p_r)^2/(2p_r)$ (≈ 5 % of the absolute line pack for ±20 bar).
<!-- source: source/gas_pipe_lp.cpp -->

#### Compressor Station

```math
\varpi_{out} \le \bar\beta^2 \varpi_{in},
\qquad
\varpi_{out} \ge \varpi_{in} \;\;(\text{unless } \texttt{allow_bypass}),
\qquad 0 \le \Psi \le \bar F
```

`allow_bypass` defaults to true for `none` / `fixed_fraction` and false
for `saldarriaga`; a `bidirectional` valve keeps both rows.

Fuel (`fuel_model`):

- `none`: no fuel (with $\bar\beta = 1$ and `allow_bypass` the station
  is a lossless regulator);
- `fixed_fraction`: $LC = \gamma^{ff}\Psi$,
  $\gamma^{ff}$ = `fuel_fraction` or $\gamma(\bar\beta^\alpha - 1)$;
- `saldarriaga`: the fuel $LC = \gamma(\beta^\alpha-1)\Psi$ written in
  $\varpi$ is $\gamma\Psi((\varpi_{out}/\varpi_{in})^{\alpha/2}-1)$,
  homogeneous of degree 1 in $\Psi$ and 0 in $\varpi$, so its Taylor
  plane at $(\Psi_0, \varpi_{in,0}, r_0\varpi_{in,0})$, $r_0 = \beta_0^2$, has
  no constant term (Euler):

$$
LC = \max\bigl(0,\ c_\Psi \Psi + c_\varpi(\varpi_{out} - r_0\varpi_{in})\bigr),
\quad c_\Psi = \gamma(\beta_0^\alpha - 1),
\quad c_\varpi = \gamma\tfrac{\alpha}{2}\Psi_0 r_0^{\alpha/2-1}/p_{in,0}^2
$$

  one row per `op_ratio` value $\beta_0$ (max of planes), with
  $0 \le LC \le \bar F$.  Each plane is exact on the slice
  $\beta = \beta_0$ (its pressure term vanishes there); elsewhere it
  is a first-order approximation, not a bound: the fuel is concave in
  the ratio (at the operating point each plane over-estimates it) and
  bilinear in $(\Psi, r)$, so the max of planes is conservative along
  the ratio and exact only on the listed slices.  The floor at 0
  applies where the plane would create gas.

  The maximum is written with $LC \ge T_j$ for each plane $T_j$ and a
  binary $z_j$ (`fuel_active`):
  $LC \le T_j + M_j(1-z_j)$, $LC \le \overline{LC}\sum_j z_j$,
  $\sum_j z_j \le 1$, with $M_j$ and $\overline{LC}$ from the pressure
  and flow limits.  The lower rows alone are tight only while fuel has a
  positive value: at a negative gas value, or bus price with an electric
  drive, the station would burn up to its rating without moving gas.  A
  single plane that is never negative is an equality, without binary.  In
  a continuous phase $z_j$ is relaxed and the excess is only bounded.
  Without `fmax` or `GasNode.pmax` there is no $M_j$: only the lower rows
  are built, with a warning.  Defaults: $\alpha = (\kappa-1)/\kappa = 0.2308$;
  $\gamma$ from the adiabatic head with `efficiency` 0.80 and
  `driver_efficiency` 0.33 (≈ 0.043); $\Psi_0 = 0.6\bar F$,
  $\beta_0 = 1 + (\bar\beta-1)/2$, $p_{in,0}$ = mid suction band.

`drive: gas` draws $LC$ at the suction node; `drive: electric` adds
$P^{el} \in [0, \bar P^{el}]$ (`power_max`) with coefficient $-1$ in
the bus balance (§5.1) and $`P^{el} = \kappa\, LC`$ (or
$\kappa\gamma^{ff}\Psi$ for `fixed_fraction`),
$\kappa = \text{LHV}\cdot\eta_{driver}/\eta_{motor}$ [MW per km³/h] (≈ 3.3).
Fail-closed (§5.8): with the motor bus inactive, $\bar P^{el} = 0$, so
the motor row forbids any compression work (no free power).

`vom_cost` $c^{vom}$ [$/MWh] prices the shaft work of both drives:
$c^{vom}\ \text{LHV}\ \eta_{driver}\ LC$ per hour.  Gas that a station
lifts and a pipe returns burns $LC$ for nothing; the cost closes that
loop down to a gas value of $-c^{vom}\ \text{LHV}\ \eta_{driver}$ [$/km³]
(gas drive) or a bus price of $-c^{vom}\ \eta_{motor}$ [$/MWh] (electric
drive), both at equal prices around the loop.
<!-- source: source/gas_compressor_lp.cpp -->

#### Gas Turbine (Generator Link)

A `GasTurbine` links generator $k$ to its delivery node $n$: the fuel
$h_k P_k$ enters the node balance, and with `min_pressure` $p_k$ the
fuel-gas pressure need is the concave capability

$$
P_k \le s_1 \varpi_n - s_1 (p_k - \delta_k)^2,
\qquad s_1 = \frac{o_k \bar P_k}{p_k^2 - (p_k-\delta_k)^2}
$$

($\delta_k$ = `pressure_band`, default 0.5 bar): zero output at
$(p_k-\delta_k)^2$, rising to $o_k\bar P_k$ at $p_k^2$.  With
`nominal_pressure` $p^{nom}_k > p_k$ a derate line from $(p_k^2, o_k\bar P_k)$
to $((p^{nom}_k)^2, \bar P_k)$ is added
($o_k$ = `derate_min_output`, default $p_k/p^{nom}_k$; without derate
$o_k = 1$).  $\bar P_k$ is the generator's `pmax`.  The rows are upper
bounds on $P_k$, but their intercept is negative, so even at $P_k = 0$
they require $\varpi_n \ge (p_k-\delta_k)^2$.  "Off below the band"
would be $P_k \le \max(0, \text{ramp})$, which is non-convex and needs a
binary.  A plant with `min_pressure` therefore keeps its delivery node at
least at the bottom of the band. A node whose `pmax` is below the band
makes the LP infeasible; drop `min_pressure` for such a plant.
Fail-closed (§5.8): when the gas turbine or its gas node is inactive the
fuel term cannot be written and $P_k$ is closed ($\le 0$): a gas unit
never generates without burning gas.
<!-- source: source/gas_turbine_lp.cpp -->

#### Outputs

`GasNode/{pi_sol, pressure_sol, balance_dual}` (pressure $=\sqrt\varpi$,
gas price \$/km³); `GasSupply/flow_sol`; `GasDemand/{load_sol,
fail_sol}`; `GasPipe/{flow_sol}` or `{flow_in_sol, flow_out_sol,
linepack_sol, linepack_dual, eini_sol, sini_sol, efin_sol}`
(`linepack_dual` = value of stored gas, \$/km³, positive), plus
`GasPipe/{weymouth_gap_sol,
pressure_error_sol}`; `GasCompressor/{flow_sol,
fuel_sol, ratio_sol, power_sol, ratio_dual}`; `GasTurbine/{fuel_sol,
pressure_gate_dual, derate_dual}`.

Out of scope (follow-ups): exact meshed optimisation (direction
binaries / SOS2 on $f|f|$; the SLP above converges to a stationary
point, not a certified global optimum), SLP inside SDDP iterations,
line-pack state across stages and SDDP phases, compressor
on/off binaries, `LngTerminal` send-out into a `GasNode`, adaptive
tangents / operating points.

#### Gas Prices and the Gas–Power Coupling

The balance dual $\lambda_n$ [\$/km³] is the nodal gas price.  The fuel
of a gas turbine enters the gas balance with coefficient $-h_k$ on the
same column $P_k$ that enters the bus balance (§5.1) with $+1$, so the
reduced-cost condition of a unit dispatched strictly between its bounds,
with no other active coupling row, reads

```math
\lambda^{\text{bus}}_{n(k)} = c_k + h_k\,\lambda_{n} + |\nu^{\text{gate}}_k|
```

where $\nu^{\text{gate}}\_k$ is the dual of its `pressure_gate` (or
`derate`) row.  The gas price is set by the marginal supply when the
network is uncongested, and by the electricity price,
$(\lambda^{\text{bus}} - c_k)/h_k$, when the delivery is limited
(`test_gas_network.cpp`, "heat-rate link and price dual units": 220
\$/MWh diesel / 0.2 km³/MWh = 1100 \$/km³).  For a flowing radial pipe
without line pack, the reduced cost of $f\_\ell$ gives
$`\lambda_b - \lambda_a = \sum_k 2K_e t_k\,\nu^{W}_{\ell,k}`$ (plus the
capacity dual), with $\nu^{W} \ge 0$ the duals of the tangent rows: the
gas price rises along the flow only when a pressure bound binds
somewhere.  A white-paper version of this section is in
[`docs/white_paper/sections/gas_network.tex`](../white_paper/sections/gas_network.tex);
the user guide with the benchmark cases is
[Gas Network](../gas-network.md).

### 5.20 Plant Configuration Groups

A `Plant` $\psi \in \mathcal{PL}$ groups the generators $\mathcal{G}_\psi$
that model operating configurations of one physical plant (e.g. the
gas-turbine-only and combined-cycle modes of a CC unit).  It creates no
column; it adds rows on the existing generation and commitment status
columns, and only when at least two members are active:

```math
\sum_{g \in \mathcal{G}_\psi} p_{g,s,t,b} \;\le\; \overline{P}_\psi
\qquad \forall\; \psi, s, t, b \qquad \text{(C79, \texttt{pmax})}
```

```math
\sum_{g \in \mathcal{G}_\psi} a_{\psi,g}\, u_{g,s,t,b} \;\le\; N_\psi,
\qquad
\sum_{g \in \mathcal{G}_\psi} u_{g,s,t,b} \;\le\; 1
\qquad \forall\; \psi, s, t, b \qquad \text{(C80)}
```

(`n_units` and `uniq_mutex`) with $`a_{\psi,g}`$ = `commit_coeffs` (default 1),
where $`u_{g,s,t,b}`$ is the status column member $g$ uses in block $b$ —
one per block by default, shared by every block of a `commitment_period` /
`commitment_breaks` window.  The count and mutex rows are written per
block; a block whose members all keep the previous block's status columns
reuses that row, so the rows are in effect one per commitment period (one
per stage when the period spans the stage).  Members without a
`Commitment` do not enter them.

`ramp_up` $`R^{up}_{\psi,t,b}`$ / `ramp_down` $`R^{dn}_{\psi,t,b}`$ [MW/h]
limit the change of the members' total output between consecutive blocks
of a chronological stage (any number of members, one included):

```math
\sum_{g \in \mathcal{G}_\psi} \bigl(p_{g,s,t,b} - p_{g,s,t,b-1}\bigr)
\;\le\; R^{up}_{\psi,t,b}\,\Delta_b,
\qquad
\sum_{g \in \mathcal{G}_\psi} \bigl(p_{g,s,t,b-1} - p_{g,s,t,b}\bigr)
\;\le\; R^{dn}_{\psi,t,b}\,\Delta_b
\qquad \text{(C81b)}
```

with $`\Delta_b`$ the real block duration (the node spacing on a
point-sampled stage, as for the unit ramps of §5.15).  For the first
block, $`p_{g,s,t,b-1}`$ is the member's column at the last block of the
previous stage when both stages are in the same LP (phase) and
`prev_stage_link` is not `none`; at the horizon start it is the constant
`initial_generation` (members without one count 0; no row when no member
sets it); at the first stage of a later phase there is no row
(generation is not a state variable).  Unlike the per-unit ramps (C64),
the rows are not gated by commitment status: they replace the PLEXOS
`<plant>maxramp` user constraints on
$`\sum (p_g - p_{g}^{\text{prev}})`$.
<!-- source: include/gtopt/plant.hpp, source/plant_lp.cpp -->

### 5.21 Data Center (Token Market)

A `DataCenter` $n$ is a site at a bus that sells **tokens**.  Its GPU
cohorts $k \in \mathcal{K}_n$ become sink demands
(`System::expand_datacenters`, `<dc>_<k>`, `sink_price: 0`): each one
contributes its served-load column $`p_{k,s,t,b} \ge 0`$ to the bus
balance, the Demand capacity row $`p_{k,s,t,b} \le X_{k,t}`$ and the
expansion, annuity and `lifetime` retirement of §5.11 for its IT
capacity $`X_{k,t}`$ [MW].  The element adds the economic layer, with
$`\eta_k`$ the cohort yield `tokens_per_mwh` [Gtok/MWh],
$`T_t = \sum_{b} \Delta_b`$ the stage hours and token rates in Gtok/h.

Facility envelope (when the site has a `capacity` or an expansion; the
facility capacity $`F_{n,t}`$ is a §5.11 capacity object with its own,
longer life):

```math
\sum_{k \in \mathcal{K}_n} p_{k,s,t,b} \;\le\; F_{n,t}
\qquad \forall\; n, s, t, b
```

Token market of decreasing price tranches $j$ (price $`P_{n,j,t}`$
[$/Gtok], width $`\bar{T}_{n,j,t}`$ [Gtok/h]) and spatial shifts
$`\sigma_{n \to m,s,t} \ge 0`$ of token demand of site $n$ served by
site $m$ (cost $`c_{n \to m,t}`$ [$/Gtok], cap $`\bar{\sigma}`$):

```math
\sum_{j} \tau_{n,j,s,t} \;-\; \sum_{m} \sigma_{n \to m,s,t}
\;+\; \sum_{m} \sigma_{m \to n,s,t}
\;-\; \sum_{k \in \mathcal{K}_n} \eta_k \sum_{b} \frac{\Delta_b}{T_t}\,
p_{k,s,t,b} \;\le\; 0,
\qquad 0 \le \tau_{n,j,s,t} \le \bar{T}_{n,j,t}
```

with objective terms
$`-\pi_s \delta_t T_t \sum_j P_{n,j,t}\, \tau_{n,j,s,t}`$ (revenue as a
negative cost) and
$`+\pi_s \delta_t T_t\, c_{n \to m,t}\, \sigma_{n \to m,s,t}`$.
The balance is a `≤` row so a firm floor that
produces more tokens than the market takes stays feasible (the excess
earns nothing).  Its dual divided by $`\pi_s \delta_t T_t`$ is the
token shadow price $`\mu_{n,t}`$ [$/Gtok], and $`\eta_k \mu_{n,t}`$ is
the willingness to pay of cohort $k$ for energy [$/MWh]: a cohort is
curtailed in block $b$ exactly when the LMP
$`\lambda_b > \eta_k \mu_{n,t}`$.  Newer, more efficient cohorts fill the expensive
tranches first, so the value of old vintages falls endogenously.

Firm share $`\phi`$ (`firm_share`) and curtailment budget $`\psi`$
(`curtail_budget`, nominal utilisation $`\nu`$ = `utilization`) over
the windows $w$ of `flex_window` (24 h of real block hours, or the
stage):

```math
p_{k,s,t,b} - \phi\, X_{k,t} + e^{f}_{k,s,t,b} \;\ge\; 0,
\qquad
\sum_{k} \sum_{b \in w} \Delta_b\, p_{k,s,t,b}
- (1-\psi)\,\nu \sum_{b \in w} \Delta_b \sum_{k} X_{k,t}
+ e^{w}_{n,s,t,w} \;\ge\; 0
```

The windows close inside the stage, so curtailment and deferral add no
SDDP state; only $X$ and $F$ cross phases (as `capainst` / `capacost`).

**Priority against public demand** (`model_options.datacenter_priority`).
Under `economic` the slacks $e$ do not exist (hard rows) and the prices
enter as given.  Under `below_public` (default) the marginal value of a
served data-center MWh — token value plus the avoided firm and budget
penalties — is bounded by $`\alpha\, c^{\text{fail}}`$ with
$`\alpha = 0.9`$ and $`c^{\text{fail}}`$ = `demand_fail_cost`.  With
$`n_\text{terms} = 1 + [\phi > 0] + [\psi \text{ set}]`$, the slacks
cost $`\alpha\, c^{\text{fail}} / n_\text{terms}`$ per MWh and the
prices are clipped to

```math
\min\Big\{P_{n,j,t},\; \frac{\alpha\, c^{\text{fail}}}{n_\text{terms} \max_k \eta_k}\Big\}
```

so public demand valued at $`c^{\text{fail}}`$ or
more is never curtailed while a data center is served.
<!-- source: include/gtopt/datacenter.hpp, source/datacenter_lp.cpp -->

### 5.22 Operating Map

An `OperatingMap` $\mathcal{M}$ is a table of values $v_{k,q}$ at
points $k$ with coordinates $x_k \in \mathbb{R}^n$ ($n \le 4$ axes),
bound to flows $f$ of one host `CarrierProcess` $p$:
$`r_f = v_q(\cdot)\, \phi_f`$ ($\phi_f$ = `factor`).  The value at a
state $s$ is the shared λ interpolant (`lambda_interp`): with the
points on a grid $G = G_1 \times \dots \times G_n$ and local cell
coordinates $t_j \in [0, 1]$,

```math
v_q(s) = \sum_{k} w_k(s)\, v_{k,q}, \qquad
w_k(s) = \prod_{j=1}^{n} \bigl(t_j\,[k_j = \text{hi}] + (1 - t_j)\,[k_j = \text{lo}]\bigr)
```

(multilinear) when every corner of the cell is a point, else the
weights of the Kuhn (Freudenthal) simplex of the cell that contains
$s$ (axes ordered by decreasing $t_j$), which needs only the $n + 1$
simplex vertices — a partial (trapezoidal) table.  A state outside
both is an error naming the block (`extrapolate: clamp` projects it
onto the grid box first).  Stage 1 adds no column and no row; it only
sets coefficients of the host's rows of §5.18:

- `fixed`: $`r_f = v_q(s^{ref})\,\phi_f`$ (the axes' `reference`),
  written into the host flow before the LP is built.
- `indexed` (every axis a per-block `schedule` $s_{t,b}$): the balance
  coefficient of flow $f$ in block $b$ is
  $`\pm v_q(s_{t,b})\, \phi_f`$ in place of $\pm r_f$.
- `modes` (axes of source `choice` define $K$ choice tuples $c_k$,
  sorted lexicographically): the host's flows are replicated per mode,
  $|M_p| = K$, with
  $`r_{f,k,b} = v_q(c_k, s_{t,b})\, \phi_f`$ (the `schedule` axes of
  the state still per block).  The modes share the capacity row of
  §5.18, so the LP chooses a time-shared mix
  $`\sum_k r_{f,k,b}\, a_{p,k,s,t,b}`$ — a convex combination of the
  tabulated points, exact at the points and an inner (secant)
  approximation of the curve between them.

Outputs: `ratio_<i>_sol` = $`\sum_k r_{f_i,k,b}\, a_k / \sum_k a_k`$
(the effective ratio of binding $i$), `state_<j>_sol` (schedule axes)
and, for `modes`, the interpolation error
$`e_{i,b} = \bigl|\sum_k r_{f_i,k,b}\, a_k - v_{q_i}(\bar s_b)\,\phi_{f_i} \sum_k a_k\bigr|`$
with $`\bar s_b = \sum_k a_k c_k / \sum_k a_k`$, the distance of the
mix from the interpolant at its mean state.
PAMPL `interp(T, x_1, …, x_n)` with data arguments is the same
$v(s)$ as a per-block coefficient of a user constraint (§5.12).
The `hull`, `sos2`, `simplex` and `select` formulations (λ columns,
convexity and link rows) are stages 2–3
([design](../design/operating-map-element.md)).
<!-- source: source/operating_map_lp.cpp, source/operating_map_expand.cpp, source/lambda_interp.cpp, source/carrier_process_lp.cpp -->

**Hydro hosts** (`host_class: turbine | pump`, design stage 6).  A map
with one `attribute` axis on the volume of reservoir $r$ (`ref:
reservoir("R").vavg`, else the host's `main_reservoir`) and optionally
one `load` axis on the unit's own flow $q$ gives the production factor
$`\kappa_u(v, q) = v_q(v, q)\,\phi`$ of a turbine (binding
`production_factor`) or the pump factor of a pump (`pump_factor`), as a
table of points instead of the min-of-lines curve of
`ReservoirProductionFactor`.  The table must be a complete grid
(multilinear interpolant) and, unless `extrapolate: clamp`, cover the
$v^{\text{fin}}$ bounds of $r$.  The LP side is the one of §5.10
(`HeadFactorLink`, shared with `ReservoirProductionFactor`); the map's
`formulation` plays the role of `production_factor_mode`:

- `fixed`: the coefficient $`\mp k\,\kappa_u(v^{ref}, q^{ref})`$ of the
  axes' `reference` ($k = \eta$ for a turbine, $1/\eta$ for a pump).
- `iterative` (default for an `attribute` axis): built at
  $`\kappa_u(v^{ini}_r, \bar q)`$ (axis `reference`, else the case
  `eini` and the flow-grid midpoint), then `update_lp` writes
  $`\mp k\,\kappa_u(V_0, q^0_b)`$ with $V_0$ as in §5.10 and $q^0_b$
  the block's flow of the last solve (only with a `load` axis).
- `taylor` (turbine only; on a pump the plane on the load would be a free
  sink at negative prices): the §5.10 plane of
  $`f(v, q) = \kappa_u(v, q)\, q`$ at $(V_0, q^0)$, with the flow
  derivative when there is a `load` axis:

```math
p_{g,s,t,b} \;\le\; \eta\Bigl[\bigl(\kappa_u^0 + q^0 \partial_q\kappa_u^0\bigr) q_{u,s,t,b}
 - (q^0)^2\, \partial_q\kappa_u^0
 + q^0\, \partial_v\kappa_u^0 \bigl(\tfrac12(v^{\text{ini}}_{r,s,t} + v^{\text{fin}}_{r,s,t}) - V_0\bigr)\Bigr]
```

  plus the guard row $`p \le \eta\,\kappa^{\max}_u\, q`$
  ($\kappa^{\max}_u$ = the table's largest value over the
  $v^{\text{fin}}$ bounds and every flow).  The slopes are those of the
  interpolant (the smaller one-sided slope on a grid line, as at an RPF
  kink).  With a volume-only table that equals an RPF curve the rows are
  identical to RPF `taylor` (`test_operating_map_hydro.cpp`), so stored
  water carries the marginal head value
  $`\eta\,\partial_v\kappa_u(V_0)\,q^0`$ per hm³ into the duals and
  the SDDP cuts, with the same stale-cut caveat.

A turbine has either a `ReservoirProductionFactor` or a hydro map (load
error otherwise).  Outputs: `state_<j>_sol` (the solved
$\tfrac12(v^{ini} + v^{fin})$, and $q$ on a `load` axis) and
`ratio_1_sol` = $\kappa_u$ at that solved state.
<!-- source: source/operating_map_hydro_lp.cpp, source/head_factor_link.cpp -->

> **Note on renumbering.** Capacity Expansion (§5.11) and User
> Constraints (§5.12) retain their numbering even though §5.13–§5.17
> add new content: §5.12 continues to reference *all* of the above
> element-specific variables and rows, so it remains the natural final
> subsection of §5.

---

## 6. Scaling and Solver Options

### 6.1 Objective Scaling

All cost coefficients (and the LP-external objective constant) are
divided by `scale_objective` ($\sigma$, default 1000 for every method)
to improve solver numerical conditioning; the solver works on
$z_{\text{LP}} = z / \sigma$.  The objective reported in
`solution.csv`, the SDDP bounds and the logs are in **physical**
monetary units, $`z = \sigma\, z_{\text{LP}}`$ (`get_obj_value`), and
row duals and reduced costs are rescaled the same way on output.
<!-- source: source/linear_interface.cpp (get_obj_value) -->

### 6.2 Voltage Angle Scaling

Voltage angles are enlarged by `scale_theta` ($\sigma_\theta$):
θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 =
milliradians.  The auto value puts the median line's KVL coefficients at
$\sigma_\theta X/V^2 \approx 1/3$: θ is a node potential accumulating
~$D$ line drops to the reference bus ($D \approx 8$–10 on the Chilean
system), so the extra factor $\approx\sqrt{D} = 3$ balances the θ
coefficient against the θ_LP magnitude (on CEN 5-year SDDP it lands near
1000, the empirically best value), keeping angle variables and
susceptance coefficients in a numerically well-conditioned range (internally the
`Bus.theta` VariableScale entry is $1/\sigma_\theta$, following the
generic $\text{physical} = \text{LP} \times \text{scale}$ convention).
Values below 1 shrink θ and log a load-time warning: before 2026-11 the
option had the inverse meaning.

### 6.3 Variable Scaling

Beyond the global objective and angle scaling factors, GTOpt supports
**per-variable scale factors** that improve LP solver numerics when
physical quantities span very different magnitudes (e.g., reservoir
volumes in dam$^3$ vs. power flows in MW).

#### Convention

All variable scales follow a single convention:

$$
x_{\text{physical}} = x_{\text{LP}} \times \sigma_x
$$

where $\sigma_x$ is the scale factor and $x_{\text{LP}}$ is the LP
decision variable. Bounds, coefficients, and right-hand sides are
adjusted consistently so that the **optimal physical solution is
invariant to the choice of scale**.

#### Component-Specific Scales

| Component | Field | Symbol | Default | Effect |
|-----------|-------|--------|---------|--------|
| Battery, ThermalStorage, HydrogenStorage, AmmoniaStorage, AllowancePool | `variable_scales` (energy) | $\sigma_E$ | auto (symmetric rule below) | SoC variable: $E_{\text{phys}} = E_{\text{LP}} \times \sigma_E$ |
| Reservoir, LngTerminal | `variable_scales` (energy) | $\sigma_V$ | auto (upper rule below) | Volume variable: $V_{\text{phys}} = V_{\text{LP}} \times \sigma_V$ |
| Bus | `scale_theta` | $\sigma_\theta$ | auto $1/(3\operatorname{median}(X/V^2))$ | Angle variable: $\theta_{\text{phys}} = \theta_{\text{LP}} / \sigma_\theta$ |

When a scale factor $\sigma_x$ is applied to a storage variable, the LP
formulation adjusts:

- **Variable bounds**: $`x_{\text{LP}} \in [\underline{x}/\sigma_x,\; \overline{x}/\sigma_x]`$
- **Objective coefficients**: multiplied by $\sigma_x$ so that
  $c \cdot x_{\text{LP}} \cdot \sigma_x = c \cdot x_{\text{phys}}$
- **Constraint coefficients**: adjusted so that physical-unit
  relationships are preserved (e.g., the SoC balance row coefficients
  absorb the ratio $\sigma_{\text{flow}} / \sigma_E$)

#### Automatic storage energy scales

Unless `variable_scales` holds an energy entry for the element (per
element or class-wide), `PlanningLP` sets a power-of-ten energy scale
from the storage size $E$ (`emax`; for batteries and the other storages
also `capacity`, then `capmax`):

$$
\sigma_E =
\begin{cases}
10^{\lceil \log_{10}(E/1000) \rceil} & E > 1000 \\
1 & 1 \le E \le 1000 \\
10^{\lfloor \log_{10} E \rfloor} & E < 1 \quad\text{(symmetric rule only)}
\end{cases}
$$

so the LP energy lies in $(100, 1000]$ for large storages and in
$[1, 10)$ for small ones.  Reservoirs and LNG terminals use the upper
branch only (`model_options.auto_scale`); batteries
(`auto_scale_batteries`) and ThermalStorage / HydrogenStorage /
AmmoniaStorage / AllowancePool (`auto_scale_storage`) use the symmetric
rule clamped to $\sigma_E \in [10^{-3}, 10^{6}]$.  The rows are not
changed: every energy coefficient, bound and cost is written in physical
units and multiplied by $\sigma_E$ at flatten time, so the optimum,
the energy-balance duals and the SDDP cut coefficients (stored per
physical unit) are invariant.

#### Generic Variable Scales (`variable_scales`)

The `options.variable_scales` array provides a uniform mechanism for
scaling any LP variable by element class, variable name, and optional
element UID:

```json
{
  "options": {
    "variable_scales": [
      {"class_name": "Reservoir", "variable": "volume", "scale": 1000.0},
      {"class_name": "Battery", "variable": "energy", "uid": 3, "scale": 10.0}
    ]
  }
}
```

Resolution priority:

1. Per-element override (matching class + variable + UID)
2. Per-class default (matching class + variable, no UID)
3. Fallback: 1.0 (no scaling)

Global options (`scale_theta`) take precedence over entries in
`variable_scales`.

> **⚠️ Important: Reservoir scaling for large hydro systems.**
> The default scale `1.0` for reservoirs is adequate for small
> systems, but will cause severe LP numerical ill-conditioning for
> large-scale hydrothermal systems. A reservoir with maximum volume
> $V_{\max} = 6 \times 10^6$ dam³ (Lake Laja scale) combined with a
> generator cost coefficient of $\sim 0.1$ $/MWh produces an LP coefficient
> ratio exceeding $10^8$ — well outside the safe range of $10^5$–$10^7$.
>
> **Best practice:** Set the energy scale to `max(1, emax / 1000)` via
> `variable_scales` so that LP volume variables are normalised to the
> $[0, 1000]$ range:
>
> ```json
> {
>   "options": {
>     "variable_scales": [
>       {"class_name": "Reservoir", "variable": "energy", "uid": 1, "scale": 6000.0},
>       {"class_name": "Reservoir", "variable": "energy", "uid": 2, "scale": 1500.0}
>     ]
>   }
> }
> ```
>
> Or use a uniform default with `uid = -1` for all reservoirs:
>
> ```json
> {
>   "options": {
>     "variable_scales": [
>       {"class_name": "Reservoir", "variable": "energy", "uid": -1, "scale": 1000.0}
>     ]
>   }
> }
> ```
>
> This matches the PLP `ScaleVol` convention (`ScaleVol = max(1, Vmax/1000)`).
> Run with `--stats` and check the LP coefficient ratio in the log output;
> a ratio above $10^7$ is a warning sign that scaling should be tuned.

### 6.3 bis Row Equilibration

After the column scales are folded in, `LinearProblem::flatten`
equilibrates the rows (`lp_matrix_options.equilibration_method`):
`ruiz` (default on a multi-bus Kirchhoff network; at most
`ruiz_max_iterations` = 5 alternating row / column passes, tolerance
$10^{-3}$), `row_max` (default otherwise: each row divided by its
largest absolute coefficient) or `none`.  Rows added later (cuts,
`add_row`) are normalised individually; SDDP cuts are normalised on
the $\alpha$ coefficient so it stays 1.  Equilibration changes neither
the optimum nor the physical duals, which are read back through the
same factors.  `lp_matrix_options.pin_logic_rows` (default `false`)
keeps the pure commitment-logic rows (status transitions, exclusion,
start tiers and limits, charge / discharge exclusivity, plant unit
counts with unit coefficients: every coefficient $\pm 1$ on a binary
column) at row factor 1 in every pass; they still enter the column
norms of Ruiz.  See [LP scales](../lp-scales.md).
<!-- source: include/gtopt/lp_matrix_options.hpp, include/gtopt/planning_options_lp.hpp (equilibration_method), include/gtopt/sparse_row.hpp (pin_scale) -->

### 6.4 Key Options Affecting the Formulation

| Option | JSON field | Default | Effect on formulation |
|--------|-----------|---------|----------------------|
| Kirchhoff mode | `use_kirchhoff` | `true` | Enables DC OPF constraints (§5.6) |
| Single bus | `use_single_bus` | `false` | Disables all network constraints (copper plate) |
| Line losses | `use_line_losses` | `true` | Enables loss modeling (§5.5) |
| Loss model | `line_losses_mode` | `adaptive` | `piecewise` (`bidirectional` on expandable lines); see the mode table in §5.5 |
| Loss pieces | `loss_segments` | `4` | $K$ of the PWL loss models (§5.5) |
| Loss price | `loss_thermal_cost` | `0.1` | \$/MWh on the loss column (§5.5) |
| Loss PWL shape | `line_losses_pwl` | `tangent` | `tangent` / `secant` / `centered` rows of `tangent_signed_flow` (§5.5) |
| KVL form | `kirchhoff_mode` | `node_angle` | `node_angle` or `cycle_basis` (§5.6) |
| Battery throughput cost | `battery_cost_eps` | `0` | \$/MWh on charge and discharge (§5.7) |
| UC formulation | `uc_formulation` | `energy_block` | `power_based` for §5.15 bis |
| Ramp discretisation | `ramp_formula` | `backward` | Point-stage ramp rows (§5.15) |
| Row equilibration | `lp_matrix_options.equilibration_method` | `ruiz` / `row_max` | §6.3 bis |
| Pinned logic rows | `lp_matrix_options.pin_logic_rows` | `false` | §6.3 bis |
| Kirchhoff threshold | `kirchhoff_threshold` | `0` | Minimum bus count for Kirchhoff activation |
| Tiny-reactance floor | `dc_line_reactance_threshold` | `1e-6` | $\lvert X/V^2 \rvert$ below which the KVL flow term is dropped (§5.6); also the LinDistFlow tie floor on $\lvert R/V^2\rvert$, $\lvert X/V^2\rvert$ (§5.6 bis) |
| Tiny-reactance mode | `tiny_reactance_mode` | `"tie"` | `tie`: zero / sub-threshold $X$ is a zero-impedance tie ($\theta_a - \theta_b = \varphi$); `dc`: legacy DC link (§5.6); LinDistFlow: $\lvert R/V^2\rvert$ and $\lvert X/V^2\rvert$ both below the floor → $w_a/t^2 = w_b$, lossless (§5.6 bis) |
| Tie-cycle mode | `tie_cycle_mode` | `"split"` | `split`: one row $`\sum_C \varepsilon_e f_e / w_e = 0`$ per cycle of zero-impedance ties and block (no free circulation, parallel ties share by rating); `keep`: legacy degenerate LP, one warning (§5.6) |
| Relative tie floor | `tiny_reactance_rel_threshold` | `0.01` | Tie floor $`\max(\epsilon_X^{\text{abs}}, \rho_X \cdot \text{median}_k\,\lvert X/V^2 \rvert)`$ per voltage level $k$; `0` = absolute floor only (§5.6) |
| Tie-floor median scope | `tiny_reactance_rel_scope` | `voltage_level` | `voltage_level`: one median per line voltage level; `global`: one median over every line (legacy) (§5.6) |
| Tie losses | `tie_line_losses` | `false` | `false`: ties are lossless; `true`: legacy, ties keep their loss model (§5.6) |
| Segment bound | `loss_segment_bound` | `true` | Ordered-fill upper bound on PWL loss segments, $\min(w_k, \max(0, \overline{F} - b_{k-1}))$ (§5.5) |
| Objective scale | `scale_objective` | `1000` | Divides all cost coefficients |
| Theta scale | `scale_theta` | auto when unset | θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians |
| Annual discount rate | `annual_discount_rate` | `0.0` | Multi-year cost discounting (now in `simulation`) |
| Demand fail cost | `demand_fail_cost` | `1000` | Load curtailment penalty for demands without `fcost` |
| Reserve fail cost | `reserve_fail_cost` | *(none)* | Enables reserve shortage variables |
| Input format | `input_format` | `"parquet"` | Time-series input format |
| Output format | `output_format` | `"parquet"` | Solution output format |
| Output compression | `output_compression` | `"zstd"` | Parquet compression codec |

### 6.5 Modeling Modes Summary

The three network modeling modes correspond to standard formulations in the
power systems literature [[11]](#ref11) [[12]](#ref12):

| Mode | Conditions | Variables | Constraints |
|------|-----------|-----------|-------------|
| **Copper plate** | `use_single_bus = true` | $p, \ell, q$ | Global balance only |
| **Transport model** | `use_kirchhoff = false`, multi-bus | $p, \ell, q, f$ | Bus balance + line capacity |
| **DC OPF** | `use_kirchhoff = true`, multi-bus | $p, \ell, q, f, \theta$ | Bus balance + Kirchhoff VL + line capacity |

### 6.6 Stochastic Dual Dynamic Programming (SDDP)

When solving multi-stage problems with many scenarios, GTOpt supports the
**Stochastic Dual Dynamic Programming (SDDP)** algorithm
[[4]](#ref4) [[5]](#ref5) [[6]](#ref6). SDDP decomposes the full problem
into a series of smaller LP sub-problems linked by **Benders cuts** that
approximate the expected future cost.

#### Problem Decomposition

For a planning horizon of $T$ stages and $S$ scenarios, the SDDP algorithm
alternates between:

1. **Forward pass** — solve each stage LP sequentially, using available
   cuts to approximate future costs:

```math
\underset{x_t}{\min} \;\; c_t^\top x_t + \alpha_{t+1}
\quad \text{s.t.} \quad A_t x_t = b_t(s),\; x_t \ge 0,\; \alpha_{t+1} \ge \hat{\alpha}_{t+1}
```

   where $\alpha_{t+1}$ is the future-cost approximation (Benders value
   function) and $\hat{\alpha}_{t+1}$ are the cuts accumulated across
   iterations.

2. **Backward pass** — starting from the last stage, compute a new Benders
   cut from the dual solution of the stage LP and add it to the previous
   stage:

$$
\hat{\alpha}_t^{(k)} : \alpha_t \ge z_t^{(k)} +
\sum_i \bar{\pi}_i^{(k)} \bigl( x_{t-1,i} - \hat{x}_{t-1,i}^{(k)} \bigr)
$$

   where $z_t^{(k)}$ is the optimal value of the stage-$t$ LP in iteration
   $k$, $\bar{\pi}\_i^{(k)}$ are the dual prices (reduced costs) of the
   linking constraints, and $\hat{x}\_{t-1,i}^{(k)}$ is the trial solution
   from the forward pass.

#### Convergence

The algorithm uses two convergence criteria, evaluated at the **end of each
training iteration** (after a paired forward + backward pass).  The final
simulation pass (a forward-only evaluation) does **not** determine
convergence — it inherits the converged status from the last training
iteration.

##### Primary criterion — gap tolerance

The solver declares convergence when the **relative optimality gap** falls
below a tolerance $\varepsilon$:

$$
\text{gap}^{(k)} = \frac{\text{UB}^{(k)} - \text{LB}^{(k)}}{\max\bigl(1, \lvert
\text{UB}^{(k)} \rvert\bigr)} < \varepsilon
\quad \text{and} \quad k \ge k_{\min}
$$

where:
- $\text{LB}^{(k)}$ = average phase-0 objective across scenes (lower bound
  on the expected cost);
- $\text{UB}^{(k)}$ = average total forward-pass cost across scenes (upper
  bound, feasible but not optimal);
- $\varepsilon$ = `convergence_tol` (default $10^{-4}$);
- $k_{\min}$ = `min_iterations` (default 2).

##### Secondary criterion — stationary gap

Some SDDP/Benders problems converge to a **non-zero stationary gap** due
to stochastic noise, problem structure, or numerical conditioning.  In
these cases the primary gap tolerance $\varepsilon$ is never reached, but
the gap stops improving.  The **stationary-gap criterion** detects this
plateau and declares convergence when the gap has not changed significantly
over a look-back window:

```math
\text{gap_change}^{(k)} =
\frac{\lvert \text{gap}^{(k)} - \text{gap}^{(k - w)} \rvert}
     {\max\bigl(10^{-10},\; \text{gap}^{(k - w)}\bigr)}
< \varepsilon_s
\quad \text{and} \quad k \ge k_{\min}
\quad \text{and} \quad k \ge w
```

where:
- $w$ = `stationary_window` (default 10) — number of iterations to look
  back;
- $\varepsilon_s$ = `stationary_tol` (default 0.0 = disabled) — relative
  gap-change tolerance;
- the denominator uses $\text{gap}^{(k-w)}$ (the earlier gap value) as the
  reference, with $10^{-10}$ as a floor to prevent division by zero when the
  gap is near zero.

The secondary criterion only fires when $\varepsilon_s > 0$ and the
primary criterion has **not** been met.  When triggered, the solver sets
both `converged = true` and `stationary_converged = true` in the
iteration result.

##### Convergence output

The `solution.csv` output file includes two convergence columns:

| Column | Description |
|--------|-------------|
| `gap` | Final relative gap $(UB - LB) / \max(1, \lvert UB \rvert)$ |
| `gap_change` | Final gap-change metric (1.0 if stationary criterion disabled) |

| JSON field | Symbol | Default | Description |
|------------|--------|---------|-------------|
| `convergence_tol` | $\varepsilon$ | $10^{-4}$ | Relative gap tolerance (primary) |
| `min_iterations` | $k_{\min}$ | 2 | Minimum training iterations before convergence |
| `max_iterations` | $k_{\max}$ | 100 | Maximum training iterations (hard stop) |
| `stationary_tol` | $\varepsilon_s$ | 0.0 | Stationary gap-change tolerance (0 = disabled) |
| `stationary_window` | $w$ | 10 | Look-back window for stationary gap check |

##### Simulation pass on the training trajectory

The bounds certify one policy: the trajectory
$`\hat x_1, \ldots, \hat x_{T-1}`$ of the last training forward pass, whose
cost is $\text{UB}^{(k)}$ and whose future-cost cuts $`\underline{Q}_t`$
make $\text{LB}^{(k)}$.  When a phase problem
$`\min_{x_t} c_t^\top x_t + \underline{Q}_{t+1}(x_t)`$ has a **face** of
optimal end states (a spilling reservoir: every end volume above some level
costs the same against the current cuts), the cuts are tight only near the
points the forward pass visited.  An interior (barrier, no crossover)
forward pass visits the centre of the face; a simplex or crossover solve of
the same problem can return a vertex on its edge, where $`\underline{Q}_{t+1}`$
still underestimates the true cost-to-go, so a *free* re-optimisation of the
simulation pass can leave the certified policy (gtopt2sddp tiny round trip:
$\text{LB} = \text{UB} = 690{,}563.10$ USD, free simulation
$875{,}234.83$ USD).  The finite-convergence argument of Philpott and Guan
[R6] relies on forward solutions that are basic (vertices) of the phase
problems; an interior forward pass is not, so the training and the
simulation must at least walk the same points.

Such a departure is a structural difference between the trained and the
simulated policy; the simulation pass does not repair it (it re-optimises
its states, as it always did; the 1.4.0 `simulation_state_mode = training`
re-run on the training trajectory was removed in 1.5.0).  It is reported:
`simulation_ub_check` (default `warn_and_unconverge`) flags

$$
\frac{\lvert \text{UB}_{\text{sim}} - \text{UB}^{(k)} \rvert}
     {\max(1, \lvert \text{UB}^{(k)} \rvert)} > \varepsilon
$$

and then marks the run as not converged.  The default
`forward_crossover_with_simulation = true` makes the training forward pass
cross over too, so both passes walk the same vertices.

[R6] A. B. Philpott and Z. Guan, "On the convergence of stochastic dual
dynamic programming and related methods," *Operations Research Letters*,
vol. 36, no. 4, pp. 450–455, 2008. doi:10.1016/j.orl.2008.01.013

#### Cut Sharing

Cuts generated in one scene can be shared with the other scenes
(`sddp_options.cut_sharing_mode`):

| Mode | Description |
|------|-------------|
| `none` | No sharing: one $\alpha$ per scene LP, bounded only by its own cuts |
| `multicut` | One column $\varphi_r$ per source scene in every scene LP; scene $r$'s cuts bound only $\varphi_r$ (PLP multicut) |
| `markov` | One column per Markov state, priced with the transition probabilities (opt-in) |
| `one_phi` / `exchangeable` | One $\alpha$; every scene's cut rescaled by $p_d / p_s$ onto the others (only for scenes proven to share the same future) |

(The former `accumulate`, `expected` and `max` modes were removed: they are
not valid for distinct sample paths, see `docs/formulation/sddp-cut-validity.md`.)

Under `multicut` the cut of scene $r$ is built from the LP of scene $r$
folded by its probability $p_r$, so $`\varphi_r \ge p_r \underline{Q}_r(x)`$.  Phase $k$ of scene $s$
prices the columns with the transition weights $w_{s,r}^k$:

```math
\min\; c_s^k x_s^k + \sum_{r} w_{s,r}^k \varphi_r^k ,
\qquad
w_{s,r}^k =
\begin{cases}
p_s & \text{uniform transition (default)} \\[2pt]
\mathbb{1}[r = s] & \text{phase } k \text{ dependent, mode persistent}
\end{cases}
```

With uniform weights the future term is $p_s \sum_r p_r Q_r$: the scene is
re-drawn at the boundary (stagewise-independent process).  A phase is
*dependent* when its last stage carries `Stage.dependent_hydrology` (PLP
`FDesh = T`, the snowmelt months); PLP then sets the transition matrix to
the identity (`FijaVar`, `plp-fijasimu.f`): the weight is 1 on the own
column and 0 on the others, so the future term is $\varphi_s = p_s Q_s$ and
the hydrological class of scene $s$ persists across the boundary.  The
probability folding composes exactly once in both cases, so the lower bound
$\sum_s V_s^0$ stays in the units of the upper bound.  The cuts other scenes
broadcast onto $\varphi_r$, $r \ne s$, of a dependent phase are valid but
unpriced rows.  The terminal phase keeps its boundary-cut pricing, and
`dependent_hydrology_mode = apertures` (default) or `off` keeps the uniform
weights everywhere (`off` reproduces the cuts of an unflagged case bit for
bit).

Under `forward_sampling = resampled` the forward pass re-draws the scene at
every phase boundary except into a phase that keeps the scene's own
hydrology: a phase with a dependent stage (its apertures keep the forward
inflow of the non-independent flows, below) and, under `persistent`, the
phase after a dependent one (identity transition).

### 6.7 Apertures — Backward-Pass Scenario Sampling

An **aperture** (from the Portuguese *abertura hidrológica* in PLP) is a
hydrological or stochastic realization used during the SDDP backward pass
to compute the expected future-cost cut. Apertures provide a Monte Carlo
sample of uncertain parameters (typically river inflows / affluents) that
are different from the forward-pass scenarios.

#### Aperture Set $\mathcal{A}$

Let $\mathcal{A} = \lbrace 1, \ldots, A\rbrace$ be the set of apertures with
probability weights $\lbrace\rho_a\rbrace_{a \in \mathcal{A}}$ normalised so that

$$
\sum_{a \in \mathcal{A}} \rho_a = 1.
$$

Each aperture $a$ references a **source scenario** $s_a$ whose affluent
data (flow column bounds) are applied to the cloned backward-pass LP.

#### Dependent-hydrology stages

A stage may be flagged `dependent_hydrology` (PLP `FDesh = T`, a snowmelt
stage) and a flow `independent_hydrology` (PLP `Hid_Indep = T`, a rain-fed
series).  Let $F^{\text{ind}}$ be the flagged flows and $s$ the scenario
of the scene being solved.  The inflow that aperture $a$ applies to flow
$f$ in stage $t$, block $b$ is

```math
q_{f,t,b}^{a,s} =
\begin{cases}
q_{f,s,t,b} & t \text{ dependent and } f \notin F^{\text{ind}} \\[2pt]
q_{f,s_a,t,b} & \text{otherwise}
\end{cases}
```

so in a dependent stage only the independent flows are re-drawn and
every other flow keeps the forward value of the scene.  Without flagged
stages (or with `sddp_options.dependent_hydrology_mode = off`) the second
line applies everywhere.  See
[SDDP — dependent-hydrology stages](../methods/sddp.md#dependent-hydrology-stages).

#### Expected Benders Cut

Instead of a single backward-pass solve, the solver generates one cut per
aperture and computes the **probability-weighted average** cut:

```math
\hat{\alpha}_t^{(k)} : \alpha_t \;\ge\;
\sum_{a \in \mathcal{A}} \rho_a \Bigl[
  z_{t,a}^{(k)} +
  \sum_i \bar{\pi}_{i,a}^{(k)} \bigl( x_{t-1,i} - \hat{x}_{t-1,i,a}^{(k)} \bigr)
\Bigr]
```

where $z_{t,a}^{(k)}$ and $\bar{\pi}_{i,a}^{(k)}$ are the objective value
and dual prices from solving the stage-$t$ LP with aperture $a$'s parameter
values.

#### Per-phase aperture weights

The weights $`\rho_a`$ are per phase.  Let $`L_t = (a_1, \ldots, a_n)`$ be
the list `Phase.apertures` of the phase holding stage $`t`$ (repeats
allowed; empty means every active aperture once), and
$`S_t \subseteq \lbrace 1, \ldots, n\rbrace`$ the positions kept by
`num_apertures` / `aperture_selection_mode` (all of them by default).
The unnormalised weight of aperture $`a`$ in phase $`t`$ is

```math
w_{t,a} =
\begin{cases}
\displaystyle\sum_{j \in S_t,\; a_j = a} \omega_{t,j}
  & \text{if } \omega_t \text{ is given} \\[6pt]
\bigl|\lbrace j \in S_t : a_j = a\rbrace\bigr| \cdot \rho^{0}_a
  & \text{otherwise}
\end{cases}
\qquad
\rho_{t,a} = \frac{w_{t,a}}{\sum_{b} w_{t,b}}
```

with $`\omega_t = (\omega_{t,1}, \ldots, \omega_{t,n})`$ the list
`Phase.aperture_probabilities` (parallel to $`L_t`$) and $`\rho^{0}_a`$
the global `probability_factor` (a non-positive value counts as 1).  The
expected cut above uses $`\rho_{t,a}`$.  A truncation by `num_apertures`
therefore renormalises over the kept entries, an aperture with
$`w_{t,a} = 0`$ is not solved, and the solve order
(`aperture_solve_order`) never changes a weight.  Validation requires
$`\omega_t`$ to have the length of $`L_t`$, finite non-negative entries
and a positive sum.  The same weights enter the probability-preserving
cut of dropped apertures and the cut oracle.

#### JSON Configuration

```json
{
  "simulation": {
    "aperture_array": [
      {"uid": 1, "source_scenario": 1, "probability_factor": 0.5},
      {"uid": 2, "source_scenario": 5, "probability_factor": 0.3},
      {"uid": 3, "source_scenario": 10, "probability_factor": 0.2}
    ]
  }
}
```

| Field | Symbol | Description |
|-------|--------|-------------|
| `source_scenario` | $s_a$ | UID of the scenario providing affluent data |
| `probability_factor` | $\rho_a$ (pre-normalisation) | Weight of this aperture in the expected cut |

When `aperture_array` is absent, the solver falls back to the legacy
`sddp_num_apertures` option: `N > 0` uses the first $N$ scenarios
(equal weights), `N = -1` uses all scenarios, `N = 0` disables apertures.

#### Boundary Cuts

Boundary cuts approximate the expected future cost **beyond the planning
horizon** — i.e. the value function at the terminal stage.  They are
analogous to PLP's "planos de embalse" (reservoir future-cost function).
Each cut constrains the future-cost variable $\alpha$ at the last phase:

```math
\alpha_{T} \;\ge\; \beta_0^{(k)} \;+\; \sum_{i} \rho_i^{(k)} \cdot x_{i,T}
```

where $x_{i,T}$ are the state variables (reservoir volumes, battery SoC)
at the last phase $T$, $\rho_i^{(k)}$ are gradient coefficients, and
$\beta_0^{(k)}$ is the intercept.  Index $k$ runs over the set of
external cuts loaded from the boundary cuts CSV file
(`system.future_cost_array[].cuts_file`, the FutureCost element read by
every method — monolithic, SDDP and cascade).

The boundary cuts are loaded according to the FutureCost `mode`
(`"phi_expectation"`, the PLP-literal NVarPhi variant, is described in
`docs/formulation/sddp-cut-validity.md`):

- **`"noload"`** — skip loading (no terminal value function).
- **`"separated"`** (default) — each cut is assigned to the scene whose
  UID matches the `scene` column in the CSV.  This corresponds to PLP's
  per-simulation future-cost planes.
- **`"combined"`** — all cuts are broadcast to all scenes.
- **`"average"`** — the NEWAVE/DECOMP average cut.  With $N$ planes $j$
  (the distinct `scene` values) and, per source iteration $\ell$ that
  holds exactly one cut of every plane,

  ```math
  \alpha_{T} \;\ge\; p_s \Big( \tfrac{1}{N} \sum_{j} \beta_{0}^{(j,\ell)}
     \;+\; \sum_i \big(\tfrac{1}{N} \sum_j \rho_i^{(j,\ell)}\big)\, x_{i,T} \Big)
  ```

  on the single α of scene `s` (cut files hold the cuts at unit
  probability; `p_s` is the scene's probability in the run).  Each such
  cut is a valid lower bound of the plane average of the FCFs, and the
  max over iterations of the averages is at most the average over planes
  of the per-plane maxima, the `"phi_expectation"` multicut value:

  ```math
  \max_\ell \tfrac{1}{N}\sum_j f_{j,\ell}(x) \;\le\;
  \tfrac{1}{N}\sum_j \max_\ell f_{j,\ell}(x)
  ```

The FutureCost `cut_filter = "dominated"` drops, after the mode's cut set
is built, every cut `k` of an α target group whose margin over the other
cuts `o` of the group is negative on the whole box `B` of the terminal
state columns:

```math
\max_{x \in B} \; \min_{o \ne k} \big[(a_k - a_o)^\top x + b_k - b_o\big]
\;<\; -\mathrm{tol}
```

The max-envelope of the group, and so the LP optimum, is unchanged on
`B`.

An optional FutureCost `iteration_limit` parameter limits loading to
the last $N$ distinct SDDP iterations (by the `iteration` column in the
CSV, corresponding to PLP's `IPDNumIte`).

> **See also**: [`docs/SDDP_SOLVER.md`](../methods/sddp.md) §4.11 for
> the CSV format specification and configuration details.

> **See also**: [`docs/SDDP_SOLVER.md`](../methods/sddp.md) for the
> complete SDDP algorithm description, convergence criteria, and
> implementation notes.

### 6.8 SDDP Benders Cuts

The SDDP algorithm builds a piecewise-linear outer approximation of the
future cost function $\alpha_t$ by accumulating **Benders cuts** across
iterations. Each cut is a linear inequality added to the LP of phase
$t{-}1$.

#### Optimality Cuts

An **optimality cut** is generated from the dual solution of a feasible
phase-$t$ LP. At iteration $k$:

```math
\alpha_{t-1} \;\ge\; z_t^{(k)} + \sum_{i \in \mathcal{S}_t}
\text{rc}_i^{(k)} \cdot \bigl( x_{t-1,i} - \hat{v}_i^{(k)} \bigr)
\qquad \forall \; k \in \mathcal{K}_{\text{opt}}
```

where:
- $z_t^{(k)}$ is the optimal objective of the phase-$t$ LP (including
  its own $\alpha_t$ term)
- $\mathcal{S}_t$ is the set of state-variable links between phases
  $t{-}1$ and $t$
- $\text{rc}\_i^{(k)}$ is the reduced cost of the dependent column for
  state variable $i$ in phase $t$, unscaled with that column's own
  scale:
  $\text{rc}\_i = \text{rc}^{\text{LP}}\_i \cdot \sigma / \text{col\_scale}\_{\text{dep}}$
  (`StateVariable::reduced_cost_physical`,
  `include/gtopt/state_variable.hpp`).  The source column's scale must
  not be used: Ruiz equilibration scales the two columns independently
- $x_{t-1,i}$ is the source column (decision variable) in phase $t{-}1$
- $\hat{v}_i^{(k)}$ is the trial value from the forward pass

Expanding and rearranging, the cut takes the canonical LP row form:

```math
\alpha_{t-1} - \sum_{i} \text{rc}_i^{(k)} \cdot x_{t-1,i}
\;\ge\; z_t^{(k)} - \sum_{i} \text{rc}_i^{(k)} \cdot \hat{v}_i^{(k)}
```

The right-hand side is stored as the cut's `rhs` field and the
coefficients $\text{rc}_i^{(k)}$ are stored as `(column_index, coefficient)`
pairs in the `StoredCut` structure.

**Units.**  Cuts are built, stored and saved in *physical* units
(money, and money per state unit such as USD/hm³), so they do not depend
on how the LP is scaled.  The solver returns the reduced cost of the
dependent column in its own LP units; it is lifted with **that column's**
scale,

```math
\text{rc}_i^{(k)} \;=\; \text{rc}^{\text{LP}}_{\text{dep}(i)}
\cdot \frac{\sigma_{\text{obj}}}{s_{\text{dep}(i)}},
```

where $\sigma_{\text{obj}}$ is `scale_objective` and $s_{\text{dep}(i)}$
the dependent (phase-$t$ `sini`) column's final scale, including the
equilibration factor.  The source column's scale $s_{\text{src}(i)}$
(phase-$t{-}1$ `efin`) enters only when the physical row is composed
into the source LP.  Ruiz equilibration gives the two columns independent
factors, so using $s_{\text{src}}$ instead of $s_{\text{dep}}$ skews every
slope by $s_{\text{dep}}/s_{\text{src}}$.  Within a phase that spans
several stages, the state $x_{t-1,i}$ is the **last** stage's end
volume.  `test_sddp_cut_exactness.cpp` checks these cuts against
hand-derived value functions under `none`, `row_max` and `ruiz`.

#### Feasibility Cuts

When the forward-pass subproblem at phase $t$ is **infeasible** (the
trial values from phase $t{-}1$ violate constraints), the solver applies
an elastic filter (see [Section 6.13](#613-elastic-filter-and-feasibility))
to obtain dual information.  With $`y_i`$ the dual of fixing row $`i`$ of
the elastic (Phase-1) clone at its optimum, $`\pi = -y`$ and
$`\Delta_i = s^{-}_i - s^{+}_i`$ the slack activation, the aggregated
forward-pass cut (`elastic_mode = single_cut`, and the aggregated
fallback of `multi_cut` / `chinneck`) is the classical L-shaped
feasibility cut [Van Slyke & Wets 1969; Birge & Louveaux 2011, §5.1]

```math
\sum_i \pi_i\, x_{t-1,i} \;\ge\; \sum_i \pi_i \bigl(\hat{x}_{t-1,i} + \Delta_i\bigr),
```

derived exactly as for the aperture cut below (convexity of the Phase-1
value $`V_t`$ plus complementary slackness
$`\sum_i \pi_i \Delta_i = V_t(\hat{x}_{t-1})`$), so it never removes a
feasible state.  It has no
$`\alpha`$ term.  Which links enter the sum is set by
`feasibility_cut_links`:

- `all` (default): every link with $`|\pi_i| \ge`$ `cut_coeff_eps`,
  including links whose slack stayed at zero.  Valid for any number
  of coupled reservoirs.
- `plp`: PLP parity (`osicallsc.cpp`): links with
  $`|\Delta_i| < (|\hat{x}_{t-1,i}| + 10^{-8})\,`$`cut_coeff_eps` are
  dropped as well.  With a single reservoir the row is identical to
  `all`.  With several coupled reservoirs it is not valid: in the
  two-reservoir example $`2(x_1 - 40) + (x_2 - 40) \ge 60`$,
  $`x_i \ge 40`$, the unique repair of the trial $`(40, 40)`$ lifts
  $`x_1`$ alone to 70, the PLP row is $`x_1 \ge 70`$, and it removes the
  feasible state $`(40, 100)`$.  The full row
  $`x_1 + \pi_2 x_2 \ge 70 + 40\pi_2`$ with $`\pi_2 \in [1/2, 1]`$ keeps it
  (`test_sddp_feasibility_cut_links.cpp`).

Units.  The fixing rows are built in LP-raw space
($`x^{LP}_i + s^{+}_i - s^{-}_i = \hat{x}^{LP}_i`$, with
$`x_i = s_i\, x^{LP}_i`$ and $`s_i`$ the effective column scale of the
dependent state column, including `variable_scales`, the reservoir /
storage auto energy scale and any equilibration factor), so the solver
dual is a price per LP unit.  The cut is written in physical units with
$`\pi_i = -y_i / s_i`$ and $`\Delta_i = s_i (s^{-}_i - s^{+}_i)`$, which
leaves $`\sum_i \pi_i \Delta_i = V_t(\hat{x}_{t-1})`$ unchanged.  With a
single link the scale cancels (the row is homogeneous), but with several
reservoirs on different scales the per-LP-unit dual weights each link by
its own $`s_i`$ and the row stops being a subgradient of $`V_t`$: on the
example above with $`s = (10, 1)`$ and the trial $`(50, 50)`$ it would read
$`10x_1 + \tfrac12 x_2 \ge 675`$ instead of $`x_1 + \tfrac12 x_2 \ge 90`$
and remove $`(40, 100)`$.
The aperture feasibility cut below and the `elastic_recursive` cut use the
same $`-y_i / s_i`$ convention.

In GTOpt, the `CutType` enum distinguishes the two:

| `CutType` | Origin | Shared across scenes? |
|-----------|--------|----------------------|
| `Optimality` | Feasible backward-pass solve | Yes (per `cut_sharing_mode`) |
| `Feasibility` | Elastic filter clone (forward pass) | Never |
| `Feasibility` (`afcut`) | Elastic clone of an infeasible backward aperture | Only with `aperture_fcut_sharing` |

#### Aperture Feasibility Cuts

With `aperture_infeasibility = feasibility_cut` an aperture LP that is
proven infeasible at the trial state $`\hat{x}_{t-1}`$ yields a feasibility
cut instead of being dropped from the expected cut.  Let the
stage-$`t`$ LP of aperture $`a`$ pin its incoming state through the fixing
rows $`x^{\text{dep}}_{t,i} + s^{+}_i - s^{-}_i = \hat{x}_{t-1,i}`$ and
define the Phase-1 value

```math
V_{t,a}(\hat{x}) \;=\; \min \Bigl\{ \sum_i c_i \bigl(s^{+}_i + s^{-}_i\bigr)
  \;:\; \text{stage-}t\text{ constraints of aperture } a,\;
  x^{\text{dep}}_{t} + s^{+} - s^{-} = \hat{x},\; s^{\pm} \ge 0 \Bigr\},
```

with the original objective zeroed and $`c_i > 0`$ the elastic slack prices
(`elastic_penalty` × the stage discount, scaled per column).  $`V_{t,a}`$ is
convex and piecewise linear in $`\hat{x}`$, and the stage is feasible for
aperture $`a`$ iff $`V_{t,a}(x) = 0`$.  With $`y_i`$ the dual of fixing row $`i`$
at the Phase-1 optimum, convexity gives
$`V_{t,a}(x) \ge V_{t,a}(\hat{x}) + y^\top (x - \hat{x})`$, so every
feasible state satisfies, with $`\pi = -y`$,

```math
\sum_i \pi_i\, x_{t-1,i} \;\ge\; \sum_i \pi_i\, \hat{x}_{t-1,i} + V_{t,a}(\hat{x}_{t-1})
  \;=\; \sum_i \pi_i \bigl(\hat{x}_{t-1,i} + \Delta_i\bigr),
\qquad \Delta_i = s^{-}_i - s^{+}_i ,
```

where the last equality is complementary slackness on the slack columns
($`\pi_i = c_i`$ when $`s^-_i > 0`$, $`\pi_i = -c_i`$ when $`s^+_i > 0`$).  The
row is installed on stage $`t{-}1`$ in the state columns $`x_{t-1}`$; each
term $`\hat{x}_{t-1,i} + \Delta_i`$ is clamped to the source box
$`[\underline{x}_{t-1,i}, \overline{x}_{t-1,i}]`$, which only moves the
right-hand side toward the achievable range (it loosens the row).  The
cut contains no $`\alpha`$ and no cost coefficient, so it is invariant to a
positive rescaling of all $`c_i`$ and to `scale_objective` / `cost_factor`
folding.  It removes $`\hat{x}_{t-1}`$ whenever $`V_{t,a}(\hat{x}_{t-1}) > 0`$.
Every link with $`|\pi_i| \ge`$ `cut_coeff_eps` is kept, including links
whose slack stayed at zero ($`\Delta_i = 0`$).  Dropping such a link (the
PLP rule, still selectable for the forward-pass cut with
`feasibility_cut_links = plp`) is only sound for a single-link repair: when a shared row prices several reservoirs and the
repair goes through one of them, the reduced row
$`\pi_1 x_1 \ge \pi_1(\hat{x}_1 + \Delta_1)`$ removes feasible states that
compensate with $`x_2 > \hat{x}_2`$.

**Tiny cut coefficients after scaling.**  With column scales
$`x_i = s_i \tilde{x}_i`$ the installed row is
$`\sum_i (a_i s_i / c)\, \tilde{x}_i`$ with one row factor $`c`$
(`scale_objective`, row equilibration).  A term with
$`|a_i s_i| <`$ `cut_coeff_raw_rel_eps` $`\cdot \max_j |a_j s_j|`$ (all
finite terms) is dropped with the same worst-case bound move below
(`lp_matrix_options.cut_coeff_raw_rel_eps`, default $`10^{-9}`$).  The
box-weighted rule below is scale-invariant
($`|a_i s_i|(u_i - l_i)/s_i = |a_i|(u_i - l_i)`$) and does not see it.

**Tiny cut coefficients.**  Every cut row
$`\underline{b} \le \sum_i a_i x_i \le \overline{b}`$ installed by SDDP
(optimality, feasibility, shared, loaded) is cleaned of terms with
$`|a_i| <`$ `cut_coeff_eps` or
$`|a_i|(u_i - l_i) <`$ `cut_coeff_rel_eps` $`\cdot \max_j |a_j|(u_j - l_j)`$.
A dropped term moves the bounds by its worst case over the column box,
$`\underline{b} \leftarrow \underline{b} - \max(a_i l_i, a_i u_i)`$ and
$`\overline{b} \leftarrow \overline{b} - \min(a_i l_i, a_i u_i)`$, so the
cleaned row is implied by the original on the box.  The box is the
column's LP box when the cut is installed: the cleaned row stays valid
only while the column's box stays inside it.  Fixed columns
($`l_i = u_i`$, e.g. $`\alpha`$ pinned at $`[0, 0]`$ before its first cut)
and unbounded columns are never dropped; a later bound that widens a
column past the box of a dropped term is logged.

**Soft → hard switch.**  With `aperture_fcut_after_drops` $`= N > 0`$ an
aperture is first dropped: the cut is built only once the same
(scene, stage, aperture) has been proven infeasible $`N`$ times.  The
default is $`N = 0`$ (the cut at the first infeasibility, the L-shaped
rule).  This changes when feasibility cuts are added, not their
validity; the optimality cut of a cell with dropped apertures follows
`aperture_drop_weighting` (below).

**Repeated cuts: outward margin (`aperture_fcut_eps`).**  With
`aperture_fcut_eps` $`= \varepsilon > 0`$ a new cut $`(a, r_a)`$ of a
(scene, stage, aperture) is compared with the previous cut $`(b, r_b)`$
of the same aperture after dividing each by its largest coefficient
($`\hat a = a/\|a\|_\infty`$, $`\hat r_a = r_a/\|a\|_\infty`$):
```math
d = \max\Big( \max_i |\hat a_i - \hat b_i| ,\;
      \frac{|\hat r_a - \hat r_b|}{\max(1, |\hat r_a|, |\hat r_b|)} \Big).
```
If $`d \le`$ `aperture_fcut_repeat_tol` the cut is a repeat and
$`k`$ = its number of consecutive repeats ($`k \ge 1`$); otherwise it
is a new cut, $`k = 0`$ and no margin is added.  The cut built at
repeat $`k`$ is
```math
\sum_i \pi_i\, x_{t-1,i} \;\ge\; r + k\,\varepsilon \max(1, |r|) + |\delta|,
\qquad r = \sum_i \pi_i (\hat{x}_{t-1,i} + \Delta_i),\quad
\delta = \sum_i \pi_i \Delta_i ,
```
i.e. the right-hand side grows by $`\varepsilon \max(1,|r|)`$ per
repetition and by the measured repair distance $`\delta`$ (the cut's
separation of $`\hat{x}_{t-1}`$, $`V_{t,a}(\hat{x}_{t-1})`$ in slack-price
units).  The margin tightens the row: it removes states inside
$`[r, r + \text{margin})`$ that the aperture LP may accept, in exchange
for a trial state strictly inside the aperture's feasible set, so a cut
that keeps being re-generated because the solver still declares the
aperture infeasible at the boundary moves away from it.  This follows
PLP's feasibility cut, which adds `FactEPS` $`\cdot|r|`$ once
(`plp-agrespd.f`, `rhs = rhs + FactEPS*ABS(rhs)`, `rowlb = rhs`); PLP's
margin does not grow with repetition.  A row whose separation
$`\delta \le`$ `cut_coeff_eps` (otherwise discarded as degenerate) is
kept when $`\delta`$ + margin clears it.  After
`aperture_fcut_max_repeats` proven infeasibilities of the aperture,
changed cuts included ($`-1`$ = auto = $`2N`$, $`N`$ = number of state
variables coupling into stage $`t`$; PLP caps the cycles with
`FactMXC`) the aperture gets no further cut, margin or dump and is
dropped (`aperture_drop_weighting`).  $`\varepsilon = 0`$ (default) leaves the
cut unchanged.

**Timing.**  Cuts built during the backward pass of iteration $`k`$ are
staged and committed after it completes, so they are active from the
forward pass of iteration $`k{+}1`$ on and never change the cut set of the
backward pass that built them.

**Optimality cut of the cell.**  When an aperture of stage $`t`$ is
infeasible at $`\hat{x}_{t-1}`$, $`\mathcal{Q}_t(\hat{x}_{t-1}) = +\infty`$.
The renormalised average over the feasible apertures,
$`\sum_{a \in F} (\rho_a / \rho_F)\,[\,z_{t,a} + \bar{\pi}_a^\top (x - \hat{x})\,]`$,
is tight at $`\hat{x}`$ but is not a lower bound of
$`\sum_{a \in \mathcal{A}} \rho_a \mathcal{Q}_{t,a}(x)`$ at states where every
aperture is feasible (the infeasible aperture's cost is replaced by the
others').  Following the L-shaped method, the cell therefore installs only
the feasibility cut(s) in that iteration and no optimality cut.

**Optimality cut with dropped apertures (`aperture_drop_weighting`).**
When apertures are dropped without a feasibility cut (`drop` mode, the
soft window $`N > 0`$, a cut that cannot be built, a time-out or an
abandoned solve), let $`F`$ be the feasible and $`D`$ the dropped
apertures, $`\rho_F = \sum_{a \in F} \rho_a`$, and
$`c_a(x) = z_{t,a} + \bar{\pi}_a^\top (x - \hat{x}) \le \mathcal{Q}_{t,a}(x)`$
the aperture cuts ($`\sum_a \rho_a = 1`$).  The renormalised cut
$`\alpha_{t-1} \ge \rho_F^{-1} \sum_{a \in F} \rho_a c_a(x)`$ is a lower
bound of $`\mathcal{Q}_t(x) = \sum_a \rho_a \mathcal{Q}_{t,a}(x)`$ only if
$`(1 - \rho_F)\,\rho_F^{-1}\sum_{a \in F}\rho_a \mathcal{Q}_{t,a}(x) \le \sum_{a \in D} \rho_a \mathcal{Q}_{t,a}(x)`$,
which fails when the
dropped apertures are the cheap ones (a full reservoir without spillway
makes the wet apertures infeasible).  The default `lower_bound` keeps the
probability mass:
```math
\alpha_{t-1} \;\ge\; \sum_{a \in F} \rho_a\, c_a(x_{t-1}) \;+\; \sum_{a \in D} \rho_a\, \underline{\alpha},
```
valid whenever $`\underline{\alpha} \le \mathcal{Q}_{t,a}(x)`$ for every
$`a`$ and $`x`$; $`\underline{\alpha}`$ is the declared `alpha_min` (e.g.
$`0`$ with non-negative costs).  Without it the cell installs no
optimality cut (`skip_cut`, always valid).  `renormalise` keeps the old
cut, tagged `rcut` and counted.

**Valuing a failed aperture (`aperture_failure_value`).**  Before an
aperture enters $`D`$ it may get its own valid term
$`\tilde c_a(x) \le \mathcal{Q}_{t,a}(x)`$ and stay in $`F`$ at its full
probability:

- `elastic`: the aperture LP with the fixed state columns relaxed by
  slacks $`s^\pm \ge 0`$ priced in money at VOLL,
  $`p_i = V |f_i| \rho_s \delta_t`$ per physical unit ($`V`$ = `demand_fail_cost`, §6.13
  "Elastic slack prices"; the same units as $`c`$), original objective
  kept,
  ```math
  V^{el}_{t,a}(\hat x) = \min\{ c^\top y + p^\top (s^+ + s^-) :
     y \text{ feasible},\; x_{dep} + s^+ - s^- = \hat x \},
  ```
  is a relaxation, so $`V^{el}_{t,a}(x) \le \mathcal{Q}_{t,a}(x)`$
  wherever $`\mathcal{Q}_{t,a}`$ is finite, and $`V^{el}`$ is convex in
  $`x`$; with $`g`$ the duals of the fixing rows (per physical unit),
  $`\tilde c_a(x) = V^{el}_{t,a}(\hat x) + g^\top (x - \hat x)`$ is a
  valid term (Proposition FC of the cut-sharing note, termwise).
- `stale`: the last optimality cut $`c_a`$ of the same (scene, stage,
  aperture): later cuts on $`\alpha_t`$ only raise
  $`\mathcal{Q}_{t,a}`$, so it stays $`\le \mathcal{Q}_{t,a}`$.
- `wettest` (default since 1.4; owner rule 2026-12-12): the
  proven-infeasible aperture $`a`$ TRANSFERS its whole probability
  $`\rho_a`$ to the optimality cut of the nearest FEASIBLE aperture
  $`t`$ on the WET side of the ordered wetness list — the feasible
  aperture with the greatest rank strictly smaller than $`a`$'s in the
  wettest → driest `Phase.apertures` list — by adding $`\rho_a`$ to
  that cut's weight in the cell's expected cut
  ($`\tilde c_a`$ is $`c_t`$, carried at the enlarged weight
  $`\rho_t + \rho_a`$): no new row, no renormalisation, the cell keeps
  its full mass, and several failures may collapse on one target.  The
  feasibility cut still carries the infeasibility, next to the
  optimality cut, in the same iteration.  Valid under-estimator: the
  cost-to-go is non-increasing in the inflow, so for $`t`$ wetter than
  $`a`$ $`c_t(x) \le \mathcal{Q}_{t,t}(x) \le \mathcal{Q}_{t,a}(x)`$
  wherever $`\mathcal{Q}_{t,a}`$ is finite.  Tighter than the 1.4.0 wet
  fill ($`\tilde c_a = c_w`$ with $`w`$ the wettest feasible aperture):
  the nearest wetter target carries a higher valid cut, so the cell's
  lower bound is at least as good.  When no feasible aperture is wetter
  than $`a`$ (it is the cell's wettest, or nothing solved): `stale`,
  else dropped.  A memo-hit duplicate of an already-transferred uid
  transfers nothing again.
- null feasibility cut (any `aperture_failure_value`, applied first):
  when the aperture's elastic Phase-1 clone solves but its feasibility
  cut is null — every $`|\pi_i| <`$ `cut_coeff_eps`, or the separation
  $`\sum_i \pi_i(\mathrm{clamp}(\hat x_i + \Delta_i) - \hat x_i)`$ is
  below it, typically with $`\hat x`$ on the edge of its box — the
  aperture is valued by the optimality cut of its PRICED elastic solve
  (`elastic_value_solve`: original objective kept, state slacks priced
  at the elastic energy value $`p_i`$):
  ```math
  \tilde c_a(x) = V^{\text{el}}_{t,a}(\hat x) + g^\top (x - \hat x),
  \qquad g_i = y_i / \mathrm{col\_scale}(dep_i),
  ```
  with $`V^{\text{el}}_{t,a}`$ the priced elastic optimum (operating cost
  plus the priced repair) and $`y`$ its fixing-row duals.  Valid:
  $`V^{\text{el}}_{t,a}`$ is convex in the trial and
  $`V^{\text{el}}_{t,a}(x) \le \mathcal{Q}_{t,a}(x)`$ wherever
  $`\mathcal{Q}_{t,a}`$ is finite (slacks $`0`$ are feasible there).
  When the repair is $`\approx 0`$ — a solver-infeasible aperture that
  is feasible to tolerance (Phase-1 $`V_{\text{unit}}`$ within the
  floor $`\max(c\,\varepsilon\,|r|,\, k\,\varepsilon_{\text{feas}})`$
  of §6.13 "Numerical accept", logged as NUMERICAL_ACCEPT) — the penalty
  term vanishes and the cut is the aperture's true cost.  That test runs
  before the feasibility cut is built: a NUMERICAL_ACCEPT aperture gets
  no feasibility cut even when its cut would not be null.  Only when the
  priced solve fails does the Phase-1 cut
  $`L + V^{1}_{t,a}(\hat x) + g^\top(x - \hat x)`$ (floor $`L`$ of
  `aperture_drop_weighting`, operating cost absent) remain as a logged
  fallback.  The aperture counts as feasible (`feasible_elastic`): its own
  probability in the expected cut, no `wettest` transfer, not a drop.
  Without a known $`L`$, or when the clone is not optimal (no duals),
  the rules above apply.
- otherwise (and under `drop_weighting`) the aperture is
  dropped and the cut follows `aperture_drop_weighting`; only these
  count as dropped (`aperture_drop_tolerance`, weight lost).

These failure paths always aggregate with the risk-neutral
expectation; under `risk_measure = "cvar"` only a cell whose apertures
all solved gets the nested mean-CVaR weights (§4.5), and the expected
cut of a failed cell stays valid for the risk measure
($`\mathbb{E} \le \rho`$).

**Cross-scene validity.**  The cut depends on stage $`t`$'s constraints and
on aperture $`a`$'s data only.  It is valid on stage $`t{-}1`$ of another
scene when that scene's stage-$`t`$ aperture LP has the same feasible set
in $`x_{t-1}`$, i.e. when scenes differ only in data the apertures
overwrite; `aperture_fcut_sharing` opts into that broadcast.

**Re-forward variant (`feasibility_cut_reforward`, PLP fasedual).**  The
row is the same,
$`\sum_i \pi_i x_{i,t-1} \ge \sum_i \pi_i\,\mathrm{clamp}(\hat{x}_{i,t-1} + \Delta_i)`$;
only its timing changes.  Within the backward step of stage $`t`$ of
iteration $`k`$ the cut is added to stage $`t{-}1`$ of the same scene at
once, the forward recursion is re-solved over $`t{-}1..t`$ (while
$`k <`$ `aperture_fcut_reduced_iterations`) or $`t{-}1..T`$, giving a new
trial state $`\hat{x}'_{t-1}`$ that satisfies every cut added so far, and
the apertures of stage $`t`$ are re-solved at $`\hat{x}'_{t-1}`$.  The
optimality cut of the cell is the usual
$`\alpha_{t-1} \ge \sum_a \rho_a [\,z_{t,a} + \bar{\pi}_a^\top (x - \hat{x}'_{t-1})\,]`$
once all apertures are feasible.  Each cycle cuts off the previous trial
state, so the cycle count is finite; it is capped by `fact_max_cycles`,
after which the remaining infeasible apertures are dropped and the cut is
renormalised (and the iteration is not converged).  The validity argument
is unchanged: each feasibility cut is valid for the scene's stage-$`t`$
feasible set, and the optimality cut is built at a trial state where the
expectation is finite.

### 6.9 Boundary Cuts and Future Cost

Boundary cuts approximate the expected future cost **beyond the planning
horizon** $T$ -- the terminal value function $\alpha_T$. They are
loaded from an external CSV file and added to the last phase of each
scene's LP before solving begins.

Each boundary cut $k$ constrains the future-cost variable at the last
phase:

```math
\alpha_T \;\ge\; \beta_0^{(k)} + \sum_{i} \rho_i^{(k)} \cdot x_{i,T}
\qquad \forall \; k \in \mathcal{K}_{\text{boundary}}
```

where $x_{i,T}$ are the state variables (reservoir volumes, battery SoC)
at phase $T$, $\rho_i^{(k)}$ are gradient coefficients, and
$\beta_0^{(k)}$ is the intercept (RHS).

**Several scenarios in one scene.**  Every scenario $s$ of a scene
$\mathcal{S}$ ends the horizon in its own state $x_{s,i,T}$, so it has its
own future cost, and every cut is one row per scenario:

```math
\min \sum_{s \in \mathcal{S}} p_s \bigl( c_s + \alpha_{s,T} \bigr),
\qquad
\alpha_{s,T} \;\ge\; \beta_0^{(k)} + \sum_i \rho_i^{(k)} x_{s,i,T}
\quad \forall\, k, \; \forall\, s \in \mathcal{S} .
```

In the LP the column is the weighted $p_s \alpha_{s,T}$ with cost 1 and
$p_s$ on the cuts; under `phi_expectation` and multicut sharing over
several scenes $p_s$ is on the column price instead.  The optimum is the
probability-weighted sum of the single-scenario problems.  With one
scenario per scene this is the LP above.

Boundary cuts are analogous to PLP's "planos de embalse" (reservoir
future-cost function). They are supported by both the SDDP and
monolithic solvers. When used with the monolithic solver, an $\alpha$
variable is added to the last phase and the cuts are applied identically.
$x_{i,T}$ is the end volume of the **last stage** of the last phase; for
the monolithic single-phase LP this is the end of the horizon.

**Reported bounds.**  Let
$\Phi(x) = \max_k \bigl(\beta_0^{(k)} + \sum_i \rho_i^{(k)} x_i\bigr)$
be the terminal FCF.  The SDDP upper bound adds up the phase costs and
leaves out the terminal $\alpha_T$, while the lower bound includes
$\Phi$ through the cut recursion.  With the α-rebase (`mean_shift`), the
UB carries the constant $\bar c$ instead.  At convergence, therefore,

```math
\text{LB} - \text{UB} \;=\; \Phi(x_T^\star) - \bar c ,
```

which is positive (LB above UB) whenever the terminal FCF at the final
volumes is above $\bar c$, even when the cuts are exact.  The size of
the gap depends on the cuts, not on how the LP is scaled.

> **See also**: [`docs/SDDP_SOLVER.md`](../methods/sddp.md) Section 4.11
> for the CSV format specification, load modes, and iteration filtering.

### 6.10 Hot Start

**Feasibility rows** (`FutureCost.load_feasibility_cuts = true`, default
false).  A cut-file row whose `type` is `feasibility` (CSV column `type`
= `feasibility` / `1`; internal SDDP Parquet row with `type = 1`) carries
no $\alpha_T$:

```math
0 \;\ge\; \beta_0^{(k)} + \sum_i \rho_i^{(k)} x_{i,T}
\quad\Longleftrightarrow\quad
\sum_i \bigl(-\rho_i^{(k)}\bigr) x_{i,T} \;\ge\; \beta_0^{(k)}
\qquad \forall\, k \in \mathcal{K}^{\text{feas}}_{\text{boundary}} .
```

It is a plain constraint on the state variables (a hard rule learned by
an earlier run, e.g. an irrigation minimum the horizon must leave room
for).  It is installed on the cut's own scene under `mode = separated`
and on every scene otherwise, once per scenario of the scene, never
mean-shifted and never part of the single-cut equality.  With the option
off the rows are skipped with a warning and the LP is the one without
them.

### 6.9.1 Feasibility-cut transfer between cascade levels

A cascade transition hands over the stored cuts of the previous level by
type: `inherit_optimality_cuts` for the optimality cuts
$`\alpha_t \ge \beta + \pi^\top x_t`$ and `inherit_feasibility_cuts`
(default 0) for the feasibility cuts $`\pi^\top x_t \ge \beta`$ that the
elastic filter produced on the previous level.  Both take the same values
(0 none, −1 keep, $N > 0$ forget after $N$ iterations; two positive values
must be equal).  The hand-off file records each cut's type, and the
loader installs a feasibility cut as a row on the state columns with no
α term, so the next level's forward pass starts inside the feasible
region already found (no elastic slack for the same rule).

### 6.10 Hot Start

The SDDP solver supports **hot-starting** from previously saved cuts to
accelerate convergence. When `hot_start` is enabled:

1. The solver loads all valid cut files from the cut directory
   (files matching `scene_<N>.csv` or `sddp_cuts.csv`)
2. Error files (prefixed with `error_`) from infeasible scenes in
   previous runs are automatically **skipped**
3. Loaded cuts are injected into the per-phase LPs before the first
   forward pass, providing an initial outer approximation of the
   future cost function
4. The SDDP iterations then refine this approximation further
5. Under `sddp_options.hot_start_cuts_persist = true` (default,
   #768) the loaded cuts also enter the cut store: the files
   rewritten under `cut_recovery_mode = replace` and the cascade hand-off
   keep them (`false`: LP rows only, the previous behaviour; never stored
   under `append`, whose combined file already holds them)

Hot start is particularly useful for:
- **Interrupted runs**: if the solver was stopped (sentinel file, time
  limit, or external signal), the saved cuts allow resumption without
  losing progress
- **Parameter sensitivity**: re-solving with slightly modified parameters
  while retaining the bulk of the cut approximation
- **Incremental refinement**: running additional iterations on top of a
  previous solution

Configuration:
```json
{
  "options": {
    "sddp_options": {
      "cut_recovery_mode": "replace",
      "cut_directory": "cuts"
    }
  }
}
```

### 6.11 Solver Timeouts

LP subproblem solves have configurable time limits to prevent the solver
from stalling on difficult instances.

| Option | Scope | Default | Description |
|--------|-------|---------|-------------|
| `sddp_options.forward_solver_options.time_limit` | SDDP forward pass | unset (none) | Time limit per LP solve (seconds) |
| `sddp_options.aperture_timeout` | SDDP backward pass | 0 (none) | Time limit per aperture LP solve (seconds) |
| `monolithic_options.solver_options.time_limit` | Monolithic solver | unset (none) | Time limit per scene LP solve (seconds) |

When a timeout is exceeded:
- The LP is saved to a debug file in `log_directory`
- A CRITICAL message is logged with the phase, scene, and elapsed time
- For SDDP: the scene is marked as failed for that iteration
- For apertures: the timed-out aperture is skipped and the solver
  continues with remaining apertures

### 6.12 Monolithic vs SDDP Equivalence

Under specific conditions, the monolithic and SDDP solvers produce
**identical optimal solutions**.

**Theorem (Finite convergence).**
For a deterministic problem (single scenario $|\mathcal{S}| = 1$) with
$T$ phases, linear cost-to-go functions, and no integer variables, the
SDDP algorithm converges finitely to the exact monolithic optimum
[[3]](#ref3)[[4]](#ref4).

**Formal statement.** Let $z^*_{\text{mono}}$ be the monolithic optimal
value:

```math
z^*_{\text{mono}} = \min \sum_{t=1}^{T} c_t^\top x_t
\quad \text{s.t.} \quad A_t x_t + B_t x_{t-1} \ge b_t,\;
x_t \ge 0 \;\; \forall \; t
```

and let $z^{(k)}\_{\text{SDDP}}$ be the SDDP lower bound at iteration
$k$. Then $z^{(k)}\_{\text{SDDP}} \to z^\*\_{\text{mono}}$ in a finite
number of iterations, provided:

1. **Single scenario** (or all scenarios evaluated) -- the backward
   pass sees the same data as the forward pass
2. **No aperture sampling** -- apertures use the full scenario set
3. **No cut sharing** (`cut_sharing_mode = "none"`) -- cuts are not
   broadcast across scenes
4. **Convergence achieved** -- the gap
   $(UB - LB) / \max(1, |UB|) < \varepsilon$

When any of these conditions is violated, the SDDP solution may differ
from the monolithic optimum (typically providing a lower bound).

> **See also**: [`docs/MONOLITHIC_SOLVER.md`](../methods/monolithic.md)
> Section 3 for additional details on equivalence conditions.

### 6.13 Elastic Filter and Feasibility

When a forward-pass subproblem at phase $t$ is infeasible (the trial
values $\hat{v}_i$ from phase $t{-}1$ violate the current phase's
constraints), the SDDP solver applies an **elastic filter** to recover
dual information for cut generation.

The elastic filter procedure:

1. **Clone** the phase-$t$ LP (deep copy via `OsiSolverInterface::clone()`)
2. **Relax** fixed state-variable columns to their physical bounds
3. **Add penalized slack variables** $s_i^+, s_i^-$ for each state
   variable link:

$$
x_i + s_i^+ - s_i^- = \hat{v}_i, \qquad s_i^+, s_i^- \ge 0
$$

4. **Modify the objective** to include elastic penalties:

$$
\min \quad c^\top x + M \sum_i (s_i^+ + s_i^-)
$$

   where $M$ is the `elastic_penalty` parameter (default $10^6$)

5. **Solve** the cloned LP with the elastic objective
6. **Extract** dual information from the clone for cut generation
7. **Discard** the clone -- the original LP is never modified

Two elastic filter modes control what happens with the extracted
information:

| Mode | JSON value | Behavior |
|------|-----------|----------|
| Single feasibility cut | `"single_cut"` (alias `"cut"`) | One Benders feasibility cut per infeasibility on phase $t{-}1$ |
| Multi-cut | `"multi_cut"` | One Benders cut + one bound cut per activated slack variable |
| Chinneck IIS (default) | `"chinneck"` (alias `"iis"`) | Per-bound cuts on the irreducible infeasible subset only |

All three modes are standard Nested Benders Decomposition variants
with cut-based convergence guarantees. The `"chinneck"` default runs an
extra IIS-detection LP solve per fcut event to drop non-essential
relaxed bounds before emitting per-bound cuts; in the worst case
(degenerate primal optimum) it falls back to behaviour identical to
`"multi_cut"`. A historical fourth mode (`"backpropagate"`, PLP-style
direct bound updates) was removed; legacy JSON values silently fall
back to the default.

> **See also**: [`docs/SDDP_SOLVER.md`](../methods/sddp.md) Section 5.4
> for a detailed comparison of elastic filter modes.

#### Numerical accept (repair $`V \approx 0`$)

A numerical infeasibility goes through the same machinery as a real
one: the elastic filter's repair tells them apart.  With $`V^1`$ the
Phase-1 clone objective minus its constant (raw LP units, slacks at
the price $`\kappa`$ per unit, `clone_price_scale`), the repair in the
units of the feasibility cut it would emit (the unit cut) is

```math
V_{\text{unit}} = V^1 / \kappa,
\qquad
|r| = \Bigl|\,V_{\text{unit}} + \sum_i \sigma_i \hat v_i\Bigr|,
```

with $`\sigma_i`$ the unit-cut coefficient of state $`i`$ (per
physical state unit) and $`\hat v_i`$ the trial (physical).  The LP is
**feasible to tolerance** iff

```math
V_{\text{unit}} \le \max\bigl(c\,\varepsilon_{\text{mach}}\,|r|,\;
k\,\varepsilon_{\text{feas}}\bigr),
```

$`c`$ = `forward_roundoff_factor` (default $`10^3`$, roundoff of the
cut itself), $`k`$ = `forward_tolerance_factor` (default 10, the
solver's own feasibility tolerance), $`\varepsilon_{\text{feas}}`$ the
solver's `feasible_eps` ($`10^{-6}`$ when unset); both sides are in
unit-cut units (physical state units times the unit-cut coefficient).
$`c = k = 0`$ disables the test.  The `forward_` names are kept though
the same floor governs the backward apertures.

Such an LP (forward phase or aperture) is a **NUMERICAL_ACCEPT**: no
feasibility cut, no backtrack, no re-solve, no other algorithm.  The
real-cost elastic clone (`elastic_value_solve`: the original objective
$`c^\top x`$ kept, the state slacks priced at the elastic energy value
$`p_i`$ below) is solved once.  Its optimum
$`V^{\text{el}} = c^\top x^{\text{el}} + \sum_i p_i (s_i^+ + s_i^-)`$
differs from the LP's cost by the priced repair only, which vanishes
with the repair.  In the **forward pass** the slacks are bounded by the
Phase-1 repair $`\bar s_i^\pm`$ plus the solver tolerance,
$`s_i^\pm \le \bar s_i^\pm + \varepsilon`$ (a state whose marginal value
exceeds $`p_i`$ would otherwise move far beyond the repair), and its
solution is installed as
the phase's: the primal $`x^{\text{el}}`$ (each fixed state column at
$`\hat v_i`$ up to the repair), the row duals $`y`$ of the LP's own
rows, the reduced costs $`c - A^\top y`$ of the LP (the clone's, plus
the fixing-row dual on each fixed state column, which is the state's
price $`\partial V/\partial \hat v_i`$) and the objective
$`V^{\text{el}} - \sum_i p_i (s_i^+ + s_i^-)`$.  It is an optimal
solution of the LP to the solver's tolerance, so the phase continues
like an optimal solve (state propagation, cut data, upper bound,
output).  In the **backward pass** the same solve values the aperture
by its optimality cut (§ aperture failure paths, null feasibility
cut).  The iteration line counts both:
`numerical_accepted=<n> (forward) <m> (apertures)`.

#### Elastic slack prices (energy valued at VOLL)

Every element that carries an energy state $x_i$ has an
**energy-equivalent factor** $f_i$ [deliverable MWh per state unit]
(`energy_equivalent_factor`; filled by validation when unset: the
downstream hydro chain for a reservoir, the mean of $1/\text{heat rate}$
over the consuming units for an LNG tank, the discharge efficiency for a
battery or carrier storage, else 1 with a warning).  **Every** elastic
slack, in **every** `penalty_scaled` elastic clone — the Phase-1 filters
(forward elastic filter, aperture feasibility cuts, chinneck) and the
elastic value cut (`aperture_failure_value = elastic`) — is priced in
money, as energy valued at VOLL, whatever `elastic_cost_model` is:

```math
p_i = V\, |f_i|\, \rho_s \delta_t
\quad [\$\text{ per physical unit}],
\qquad
c_i = \frac{p_i\, s_i}{\kappa}\quad[\text{raw LP coefficient}],
```

where $V = \max(1, V_{sys})$ \$/MWh and $V_{sys}$ is the system VOLL:
the global `demand_fail_cost` when positive, else the largest finite
positive per-demand curtailment price (inline `Demand.fcost`,
`Demand.fail_segments` and global `demand_fail_segments` costs of the
sheddable demands; `PlanningOptionsLP::elastic_voll` / `system_voll`).
When the system has no VOLL or it is below 1 \$/MWh, e.g. hard demand
with `demand_fail_cost: 0` and no `fcost`, the 1 \$/MWh fallback price
applies so the elastic cuts never lose their cost (one validation
warning).  The accepted elastic repair of the forward pass
(`forward_accept_elastic`) prices its invented state energy at the same
$V |f_i| \rho_s \delta_t$ and minimises that price alone, with
$`c = 0`$ in the clone.  $\rho_s \delta_t$ is the `CostHelper` cost factor (scenario
probability × discount of the first stage of phase $t$, the folding of
every objective coefficient of that phase LP, which the aperture clones
inherit), $s_i$ the column scale of the dependent column (one raw slack
unit moves it by $s_i$ physical units) and $\kappa$ = `scale_objective`
(applied once, by `add_col`).  No other cost enters the price: the
former `state_violation_cost`, element `scost` and `elastic_energy_value`
were removed.

- **Elastic-value solves** (`aperture_failure_value = elastic`) keep the
  original objective and use $c_i$ as written: the clone value is a
  relaxation of the aperture cost in objective units, and its duals are
  read like any optimality cut.
- **Phase-1 clones** (objective zeroed: forward elastic filter, aperture
  feasibility cuts) divide every $c_i$ by the common reference
  $\bar c = \bar\sigma \rho_s \delta_t / \kappa$ ($\bar\sigma$ the
  global state-violation cost) and multiply by the mode's base price
  (`elastic_penalty × discount`; 1 per physical unit in
  `elastic_recursive`).  The slack weights become
  $w_i s_i = (\sigma_i / \bar\sigma) f_i s_i$ [MWh per raw unit],
  so the fixing-row duals — the feasibility-cut coefficients — are
  energy-weighted repair prices, independent of `scale_objective`, the
  probability, the discount and the VOLL level.  Any positive weights
  give a valid Phase-1 objective (a valid elastic-filter certificate up to scale); the
  energy weights repair the cheapest **energy** first instead of the
  cheapest physical unit.
- **Price blend** (`sddp_options.elastic_energy_alpha` $\alpha \in [0,1]$,
  default 1; `sddp_options.elastic_base_cost` $b$, dimensionless): with
  $\bar p = V \rho_s \delta_t$ the money value of one MWh,
  ```math
  \tilde p_i = \max\bigl((1-\alpha)\, b\,\bar p + \alpha\, p_i,\;
  \varepsilon\, b\, \bar p\bigr), \qquad \varepsilon = 10^{-3},
  ```
  both terms in money.  Unset $b$ is the mean $\frac1n\sum_i |f_i|$ over
  the phase's states with an energy factor, so $b\bar p$ is $V$ × the mean
  energy factor: the uniform money price.  `elastic_cost_model = energy`
  uses this blend; `penalty` (the default) takes $\alpha = 0$: the uniform
  price $b \bar p$ on every state (flat per physical unit, in money).
- **States without an energy factor** ($f_i = 0$: rights, flow states,
  decision variables) get the mean $p_j$ of the phase's energy states
  (else $\bar p$ per unit), never a bare LP unit, with one warning each.
- **Elastic-value solves** keep the original objective: the clone value
  $V_{el}$ is the aperture cost plus the money value of the state
  violation, a relaxation of the aperture LP ($V_{el} \le Q$ wherever $Q$
  is finite), and its fixing-row duals $y_i$ give the cut
  $\alpha - \sum_i g_i x_i \ge V_{el} - \sum_i g_i \hat x_i$,
  $g_i = y_i / s_i$ [\$ per physical unit].
- **Phase-1 clones** zero the objective: the clone is homogeneous in the
  slack prices, so pricing them in money changes $V$ and every
  fixing-row dual by one positive factor and leaves the repair unchanged.
  The cut builders divide the duals by the clone's
  $\kappa_{\text{price}} = b\bar p / \pi_{\text{legacy}}$
  (`RelaxedVarInfo::price_scale`; $\pi_{\text{legacy}}$ =
  `elastic_penalty × discount`, × $b$ under the energy model), so the
  feasibility-cut rows — and every threshold, margin and dedup applied
  to them — are the legacy rows: one price definition, unchanged cuts.
- **Unit chain** (any column scaling): `get_row_dual` returns the raw
  dual × $\kappa$, i.e. \$ per raw unit of the dependent column; dividing
  by $s_i$ gives \$ per physical unit, $= \tilde p_i$ at an active slack:
  the slack price per physical unit, the cut coefficients and $V$ (\$,
  `get_obj_value`) are invariant to $s_i$ and to `scale_objective`.
- `elastic_mode = state_repair` (PLP `AgrElastici`, unit price with the
  rc tilt) and `farkas_recursive` (Füllner–Rebennack $e^\top y$, unit
  price per physical unit) are on the same money scale: their slacks
  cost $\kappa_{\text{price}}$ × the unit price (× the energy weight
  under `energy`), and the installed-cut slacks $z_r$ cost
  $\kappa_{\text{price}}$ × row scale.  The whole clone is then a
  $\kappa_{\text{price}}$-multiple of the unit clone under `penalty`,
  so $\sigma$, $\omega$ and $V$ carry $\kappa_{\text{price}}$; the
  builders divide them by it and the §17.3 intercept
  $\sigma^\top\hat v + V$ composes across phases with the installed
  cuts (stored in unit form) exactly as before.

### 6.14 Cascade Solver — Multi-Level Decomposition

The **Cascade solver** (`method = "cascade"`) extends the SDDP
algorithm with an outer loop over multiple **levels**, each with its own LP
formulation and solver parameters.  The key idea is progressive refinement:
start from a simplified model (e.g. single-bus / copper-plate) that
converges quickly, then warm-start subsequent levels with increasingly
detailed network models.

> **See also**: [`docs/CASCADE_SOLVER.md`](../methods/cascade.md) for the
> complete configuration reference, implementation details, and worked
> examples.

#### Multi-Level Structure

A cascade consists of $L$ ordered levels $\ell = 0, 1, \ldots, L-1$.
Each level defines:

- **LP formulation** $\mathcal{M}_\ell$: network topology, Kirchhoff
  constraints, line losses, scaling (via `model_options`)
- **Solver parameters** $\Theta_\ell$: iteration limits, apertures,
  convergence tolerance (via `sddp_options`)
- **Transition rules** $\mathcal{T}_\ell$: cut inheritance and dual
  thresholds (via `transition`)

At each level, the cascade solver internally runs an SDDP solver (§6.6)
with the specified LP and parameters.

#### Cut Inheritance

When level $\ell$ receives cuts from level $\ell{-}1$, the transfer uses
LP **column names** (not indices) for cross-LP resolution.  This allows
cuts generated with one LP structure (e.g. single-bus, where theta columns
do not exist) to be applied to a different structure (e.g. multi-bus with
Kirchhoff).

Formally, a stored optimality cut from level $\ell{-}1$:

```math
\alpha_t \;\ge\; z_t^{(k)} + \sum_{i \in \mathcal{S}}
\bar{\pi}_i^{(k)} (x_{t{-}1,i} - \hat{x}_{t{-}1,i}^{(k)})
```

is serialized with column names $\lbrace\text{name}(i)\rbrace$ and deserialized at
level $\ell$ by resolving each name to the corresponding column index in
the new LP $\mathcal{M}_\ell$.  Columns that do not resolve (e.g. a theta
variable in a single-bus LP) are skipped.

**Cut forgetting**: when `inherit_optimality_cuts = N` (positive integer),
the inherited cuts are kept for at most $N$ training iterations, then
discarded.  The solver re-solves with only self-generated cuts for the
remaining iteration budget.

#### Iteration Budget

The cascade supports two levels of iteration control:

- **Per-level budget**: $k^{\ell}_{\max}$ = `CascadeLevelMethod::max_iterations`
- **Global budget**: $K_{\max}$ = `CascadeOptions::sddp_options::max_iterations`

The effective per-level limit is:

```math
k^{\ell}_{\text{eff}} = \min\bigl(k^{\ell}_{\max},\; K_{\max} - \sum_{j < \ell} k^{j}_{\text{used}}\bigr)
```

When the global budget is exhausted, the cascade stops regardless of which
level is active.

#### Convergence Behavior

- If level $\ell$ converges ($\text{gap}\_\ell < \varepsilon\_\ell$) at an
  intermediate position ($\ell < L-1$), the cascade **continues** to the
  next level for further refinement.
- If the **final** level ($\ell = L-1$) converges, the solver returns
  immediately.
- If the global iteration budget is exhausted, the solver stops and
  reports non-convergence.
- The overall convergence flag is taken from the last iteration result
  across all levels.

#### Typical Cascade Patterns

```
Pattern 1: Uninodal → Full Network (2 levels)
  Level 0: use_single_bus=true, Benders (no apertures), fast convergence
  Level 1: use_kirchhoff=true, SDDP with apertures, inherits cuts

Pattern 2: Training → Refinement (2 levels, same LP)
  Level 0: N iterations, generate cuts
  Level 1: reuse LP, inherit cuts → converge faster

Pattern 3: Progressive (3 levels)
  Level 0: uninodal Benders → rough trajectory
  Level 1: full network + cuts from L0 → guided convergence
  Level 2: reuse L1's LP + inherit cuts from L1 → fast final refinement
```

---

## 7. Mapping: JSON Fields → Mathematical Symbols

This table maps the JSON input fields (used in planning files) to the
mathematical symbols used in this formulation.

### System Options

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `options.scale_objective` | $\sigma$ | Objective scaling |
| `options.scale_theta` | $\sigma_\theta$ | Angle scaling |
| `simulation.annual_discount_rate` | $r$ | Discount rate (also accepted in `options`) |
| `options.use_kirchhoff` | — | Enable DC OPF |
| `options.use_single_bus` | — | Copper-plate mode |
| `options.use_line_losses` | — | Enable line losses |
| `options.demand_fail_cost` | $c^{\text{fail}}_d$ | Curtailment penalty |
| `options.reserve_fail_cost` | $c^{\text{rfail}}$ | Reserve penalty |
| `options.model_options.objective_mode` | — | `"cost"` (default) or `"emissions"` (§5.14 bis). Emission price and cap are `EmissionZone` fields (see Emissions below) |
| `options.model_options.emission_slack_zone` | $r$ | Reference zone of the emissions objective (§5.14 bis); `"none"` = absolute prices |
| `options.method` | — | Solver: `"monolithic"` or `"sddp"` |
| `options.variable_scales` | $\sigma_x$ | Per-variable scale factors (Section 6.3) |
| `system.future_cost_array[].cuts_file` | — | CSV with boundary cuts for last phase (Section 6.9) |
| `system.future_cost_array[].valuation` | — | Valuation mode: `"end_of_horizon"` or `"present_value"` |
| `system.future_cost_array[].mode` | — | Load mode: `"noload"`, `"separated"`, `"combined"`, `"phi_expectation"`, `"average"` |
| `system.future_cost_array[].cut_filter` | — | Cut-set reduction: `"none"`, `"dominated"` (drop cuts dominated on the terminal state box) |
| `system.future_cost_array[].iteration_limit` | — | Keep the cuts of the last $N$ source iterations (0 = all) |
| `options.sddp_options.hot_start` | — | Enable hot-start from saved cuts (Section 6.10) |
| `options.sddp_options.save_per_iteration` | — | Save cuts after each iteration (default: true) |
| `options.sddp_options.solve_timeout` | — | LP solve time limit in seconds (Section 6.11) |
| `options.sddp_options.aperture_timeout` | — | Aperture LP time limit in seconds (Section 6.11) |

### Simulation Structure

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `simulation.scenario_array[].probability_factor` | $\pi_s$ | Scenario weight |
| `simulation.stage_array[].discount_factor` | $\delta_t^{\text{user}}$ | Stage discount |
| `simulation.block_array[].duration` | $\Delta_b$ | Block duration (h) |
| `simulation.aperture_array[].source_scenario` | $s_a$ | Source scenario UID for aperture |
| `simulation.aperture_array[].probability_factor` | $\rho_a$ | Aperture probability weight |

### Generator

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `generator_array[].gcost` | $c_g$ | Variable cost (\$/MWh) |
| `generator_array[].pmin` | $\underline{P}_g$ | Min output (MW) |
| `generator_array[].pmax` | $\overline{P}_g$ | Max output (MW) |
| `generator_array[].capacity` | $\bar{C}_g^0$ | Installed capacity (MW) |
| `generator_array[].lossfactor` | $\lambda_g$ | Injection loss |
| `generator_array[].emission_rate` | $f_{\nu,t}$ | Legacy CO₂ rate (tCO₂/MWh), folded into a `co2` `EmissionSource` |
| `generator_array[].fuel` | — | FK to `Fuel` (price, emission factors) |
| `generator_array[].pmax_segments` | $\overline{P}_{g,k}$ | Piecewise heat-rate power breakpoints (MW) |
| `generator_array[].heat_rate_segments` | $h_{g,k}$ | Heat rate per segment (fuel unit/MWh) |
| `generator_array[].expcap` | $M_g$ | MW per module |
| `generator_array[].expmod` | $\overline{m}_g$ | Max modules |
| `generator_array[].annual_capcost` | $K_g^{\text{cap}}$ | \$/year per module |

### Demand

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `demand_array[].lmax` | $\overline{L}_d$ | Max demand (MW) |
| `demand_array[].lossfactor` | $\lambda_d$ | Withdrawal loss |
| `demand_array[].emin` | $E_d^{\min}$ | Minimum energy (MWh per stage, or per day) |
| `demand_array[].ecost` | $c^{e}_{d,t}$ | Shortfall price (`served`) / `lman` reward (\$/MWh) |
| `demand_array[].emin_mode` | — | `served` (default) or `lman` |

### Line

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `line_array[].tmax_ab` | $\overline{F}_l^{ab}$ | Capacity $a \to b$ (MW) |
| `line_array[].tmax_ba` | $\overline{F}_l^{ba}$ | Capacity $b \to a$ (MW) |
| `line_array[].reactance` | $X_l$ | Reactance (p.u.) |
| `line_array[].tcost` | $c_l$ | Transfer cost (\$/MWh) |
| `line_array[].lossfactor` | $\lambda_l$ | Transmission loss |

### Battery

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `battery_array[].emin` | $\underline{E}_e$ | Min energy (MWh) |
| `battery_array[].emax` | $\overline{E}_e$ | Max energy (MWh) |
| `battery_array[].eini` | $E_e^0$ | Initial energy (MWh) |
| `battery_array[].efin` | $E_e^{\text{fin}}$ | Final energy (MWh) |
| `battery_array[].input_efficiency` | $\eta_e^{\text{in}}$ | Charge efficiency |
| `battery_array[].output_efficiency` | $\eta_e^{\text{out}}$ | Discharge efficiency |
| `battery_array[].annual_standing_loss` | $\mu_e$ | Annual self-discharge |
| `variable_scales` (Battery, energy) | $\sigma_E$ | Energy variable scale factor (Section 6.3) |

### Converter

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `converter_array[].conversion_rate` | $\rho_v$ | Power conversion factor |

### Reserve Zone

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `reserve_zone_array[].urreq` | $\overline{R}_z^{\text{up}}$ | Up-reserve req (MW) |
| `reserve_zone_array[].drreq` | $\overline{R}_z^{\text{dn}}$ | Down-reserve req (MW) |

### Reserve Provision

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `reserve_provision_array[].urmax` | — | Max up-reserve (MW) |
| `reserve_provision_array[].urcost` | $c_p^{\text{ur}}$ | Up-reserve cost |
| `reserve_provision_array[].drmax` | — | Max down-reserve (MW) |
| `reserve_provision_array[].drcost` | $c_p^{\text{dr}}$ | Down-reserve cost |
| `reserve_provision_array[].factor` | $\gamma_{p,t}$ | Provision factor |

### Hydro Components

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `waterway_array[].fmin` | $\underline{Q}_w$ | Min water flow (m³/s) |
| `waterway_array[].fmax` | $\overline{Q}_w$ | Max water flow (m³/s) |
| `waterway_array[].lossfactor` | $\lambda_w$ | Transport loss |
| `reservoir_array[].emin` | $\underline{V}_r$ | Min volume (hm³) |
| `reservoir_array[].emax` | $\overline{V}_r$ | Max volume (hm³) |
| `reservoir_array[].spill_om_cost`, `model_options.spill_om_cost` | $c_r^{\text{om}}$, $c^{\text{om}}$ | Spill O&M cost (\$/hm³, §4.2) |
| `variable_scales` (Reservoir, energy) | $\sigma_V$ | Volume variable scale factor (Section 6.3) |
| `turbine_array[].conversion_rate` | $\kappa_u$ | Water-to-power factor |
| `turbine_array[].main_reservoir` | — | Reservoir for efficiency lookup |
| `reservoir_production_factor_array[].mean_production_factor` | $\bar{\kappa}_u$ | Fallback production factor |
| `reservoir_production_factor_array[].segments[].volume` | $v_i$ | Volume breakpoint (hm³) |
| `reservoir_production_factor_array[].segments[].slope` | $m_i$ | Marginal production factor per hm³ |
| `reservoir_production_factor_array[].segments[].constant` | $c_i$ | Production factor intercept |
| `reservoir_seepage_array[].constant` | $a_i$ | Default seepage constant |
| `reservoir_seepage_array[].slope` | $b_i$ | Default seepage slope |
| `reservoir_seepage_array[].segments[].volume` | $V_k$ | Volume breakpoint (hm³) |
| `reservoir_seepage_array[].segments[].slope` | $b_k$ | Seepage slope at breakpoint |
| `reservoir_seepage_array[].segments[].constant` | $c_k$ | Seepage rate at breakpoint |

### Hydro Pump

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `pump_array[].waterway` | — | FK to the pumping waterway |
| `pump_array[].demand` | — | FK to the electrical demand (pump motor load) |
| `pump_array[].pump_factor` | $\phi_h$ | Power consumed per unit flow (MW/(m³/s)) |
| `pump_array[].efficiency` | $\eta_h$ | Pump efficiency (p.u., default 1.0) |
| `pump_array[].capacity` | $\overline{Q}_h$ | Maximum pump flow (m³/s) |
| `pump_array[].main_reservoir` | — | Reservoir whose volume drives variable pump factor (SDDP) |

### LNG Terminal

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `lng_terminal_array[].emin` | $\underline{V}_\tau$ | Minimum tank volume (m³) |
| `lng_terminal_array[].emax` | $\overline{V}_\tau$ | Maximum tank volume (m³) |
| `lng_terminal_array[].eini` | $e_\tau^0$ | Initial tank volume (m³) |
| `lng_terminal_array[].efin` | $e_\tau^{\text{fin}}$ | Target final tank volume (m³) |
| `lng_terminal_array[].ecost` | — | Holding cost per m³ stored (\$/m³) |
| `lng_terminal_array[].annual_standing_loss` | $\lambda_\tau$ | Annual boil-off rate (p.u./year) |
| `lng_terminal_array[].delivery` | $D_{\tau,t}$ | Scheduled LNG arrival volume per stage (m³) |
| `lng_terminal_array[].sendout_max` | — | Max regasification rate (m³/h) |
| `lng_terminal_array[].sendout_min` | — | Min regasification rate (m³/h) |
| `lng_terminal_array[].flare_cost` | — | Gas-side flare O&M (\$/km³ gas) |
| `lng_terminal_array[].flare_capacity` | — | Gas-side flare capacity (km³ gas/h) |
| `lng_terminal_array[].flow_conversion_rate` | $\rho_\tau$ | Unit-conversion factor m³/(m³/h·h) (default 1.0) |
| `lng_terminal_array[].mean_production_factor` | — | Energy content of LNG (MWh/m³, for SDDP state valuation) |
| `lng_terminal_array[].soft_emin` | — | Soft minimum tank volume (m³, penalised) |
| `lng_terminal_array[].soft_emin_cost` | — | Penalty for crossing `soft_emin` (\$/m³) |
| `lng_terminal_array[].generators[].generator` | — | FK to the consuming generator |
| `lng_terminal_array[].generators[].heat_rate` | $\eta_g^{hr}$ | Fuel consumption per MWh (m³\_LNG/MWh, default 1.0) |

### Unit Commitment

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `commitment_array[].generator` | — | FK to the committed generator |
| `commitment_array[].startup_cost` | $\text{SU}_g$ | Startup cost (\$/start) |
| `commitment_array[].shutdown_cost` | $\text{SD}_g$ | Shutdown cost (\$/stop) |
| `commitment_array[].noload_cost` | $\text{NL}_g$ | No-load cost while committed (\$/hr) |
| `commitment_array[].startup_wear_cost` | $\text{SW}_g$ | Wear part of a start (\$/start) |
| `commitment_array[].wear_hour_cost` | $a_g$ | Operation wear per committed hour (\$/h) |
| `commitment_array[].wear_load_cost` | $b_g$ | Operation wear per MWh above Pmin (\$/MWh, any sign) |
| `commitment_array[].min_up_time` | $T_g^{\text{up}}$ | Minimum up time (hours) |
| `commitment_array[].hot_min_up_time`, `.warm_min_up_time`, `.cold_min_up_time` | $T_g^{\text{up},k}$ | Minimum up time by start type (hours, C65k) |
| `commitment_array[].initial_start_type` | — | Start type of a unit online at t=0 (C65₀) |
| `commitment_array[].min_down_time` | $T_g^{\text{dn}}$ | Minimum down time (hours) |
| `commitment_array[].ramp_up` | — | Ramp-up limit while online (MW/hr) |
| `commitment_array[].ramp_down` | — | Ramp-down limit while online (MW/hr) |
| `commitment_array[].startup_ramp` | — | Max output in startup block (MW) |
| `commitment_array[].shutdown_ramp` | — | Max output in shutdown block (MW) |
| `commitment_array[].initial_status` | $u_g^{\text{init}}$ | Initial on/off state (1 = online) |
| `commitment_array[].initial_hours` | $H_g^0$ | Hours already in `initial_status` at t=0 (min up / down carry-over, C65₀) |
| `commitment_array[].relax` | — | LP relaxation: binary → continuous in [0,1] |
| `commitment_array[].must_run` | — | Force committed: $u = 1$ always |
| `commitment_array[].commitment_period` | — | Binary variable resolution (hours) |
| `commitment_array[].uc_formulation` | — | `energy_block` / `power_based` (overrides `model_options.uc_formulation`, §5.15 bis) |
| `commitment_array[].startup_trajectory` | $P^{SU}_i$ | Power-based start-up trajectory (MW, every `trajectory_step` h) |
| `commitment_array[].shutdown_trajectory` | $P^{SD}_i$ | Power-based shut-down trajectory (MW) |
| `commitment_array[].trajectory_step` | $h$ | Trajectory sample spacing (h, default 1) |
| `commitment_array[].hot_start_cost` | — | Startup cost when recently offline (\$/start) |
| `commitment_array[].warm_start_cost` | — | Startup cost at medium offline (\$/start) |
| `commitment_array[].cold_start_cost` | — | Startup cost when long offline (\$/start) |
| `commitment_array[].hot_start_time` | — | Hot start when offline $<$ this (h) |
| `commitment_array[].cold_start_time` | — | Cold start when offline $\geq$ this (h) |
| `simple_commitment_array[].uid` | — | Unique identifier (deprecated alias of `commitment_array`, §5.16) |
| `simple_commitment_array[].name` | — | Human-readable name |
| `simple_commitment_array[].active` | — | Activation schedule (bool\|array\|string) |
| `simple_commitment_array[].generator` | — | FK to the committed generator |
| `simple_commitment_array[].dispatch_pmin` | $\underline{P}_g^d$ | Dispatch minimum when committed (MW), read as `Commitment.pmin` |
| `simple_commitment_array[].relax` | — | LP relaxation: binary → continuous |
| `simple_commitment_array[].must_run` | — | Force committed: $u = 1$ always |
| `stage_array[].chronological` | — | `true` when blocks are hourly-consecutive (full UC; `false` = block formulation, §5.16) |

### Inertia Zone and Provision

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `inertia_zone_array[].requirement` | $\overline{R}_{z,t,b}^{H}$ | Min inertia requirement (MWs) |
| `inertia_zone_array[].cost` | — | Shortage penalty (\$/MWs) |
| `inertia_provision_array[].generator` | — | FK to the providing generator |
| `inertia_provision_array[].inertia_zones` | — | Colon-separated list of InertiaZone IDs/names |
| `inertia_provision_array[].inertia_constant` | $H_p$ | Machine inertia constant (seconds) |
| `inertia_provision_array[].rated_power` | $S_p$ | Rated apparent power (MVA) |
| `inertia_provision_array[].provision_max` | $\overline{R}_{p,t,b}^{H}$ | Max inertia provision (MW) |
| `inertia_provision_array[].provision_factor` | $\Phi_{p,t}$ | Effectiveness factor (MWs/MW) |
| `inertia_provision_array[].cost` | — | Provision cost (\$/MW) |

### Emissions

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `emission_array[]` | $\epsilon$ | Pollutant (`co2`, `ch4`, `nox`, …) |
| `emission_zone_array[].emissions[].weight` | $\mu_{z,\epsilon}$ | CO₂-eq weight (GWP), default 1 |
| `emission_zone_array[].price` | $c^{\text{em}}_{z,t}$ | Emission price (\$/t) |
| `emission_zone_array[].cap` | $\overline{E}_{z,t}$ | Cap per (scenario, stage) (t) |
| `emission_zone_array[].cap_cost` | $c^{\text{cap}}_{z,t}$ | Soft-cap penalty (\$/t); hard cap when unset |
| `emission_zone_array[].allowance_pool` | $a(z)$ | FK to `AllowancePool`; replaces the cap row |
| `emission_source_array[].rate` | $f_{\nu,t}$ | Combustion rate (t/MWh) |
| `emission_source_array[].upstream_rate` | $f^{\text{up}}_{\nu,t}$ | Upstream (well-to-tank) rate (t/MWh) |
| `emission_source_array[].fuel_rate` | $\phi_{\nu,t}$ | Combustion factor on the fuel burn (t/fuel unit) |
| `emission_source_array[].upstream_fuel_rate` | $\phi^{\text{up}}_{\nu,t}$ | Upstream factor on the fuel burn (t/fuel unit) |
| `generator_array[].emission_captures[].rate` | $\eta^{\text{cap}}_{g,\epsilon,t}$ | CCS capture fraction |
| `generator_array[].emission_captures[].cost` | $c^{\text{ccs}}_{g,\epsilon,t}$ | Capture cost (\$/t captured) |
| `fuel_array[].emission_factors[]` | — | Per-fuel-unit factors; with scalar `heat_rate` they generate sources |

The former `options.model_options.emission_cost` and `emission_cap`
were removed; their role is taken by a system-wide zone `price` and
`cap`.

### Line Losses

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `line_array[].line_losses_mode` / `model_options.line_losses_mode` | — | Loss model (default `adaptive`) |
| `line_array[].loss_segments` / `model_options.loss_segments` | $K$ | PWL pieces (default 4) |
| `line_array[].loss_pwl_layout` | — | `uniform` / `midpoint` / `equal_error` / `tangent` (piecewise) |
| `line_array[].loss_thermal_cost` | $\varepsilon_l$ | Loss-column price (\$/MWh, default 0.1) |
| `line_array[].loss_envelope` | $E_l$ | PWL envelope decoupled from the rating (MW) |
| `line_array[].loss_allocation_mode` / `model_options.loss_allocation_mode` | — | `receiver` / `sender` / `split`; unset: `split` under `tangent_signed_flow` (always `split` there), `receiver` otherwise |
| `line_array[].resistance`, `voltage` | $R_l$, $V_l$ | $c_l = R_l / V_l^2$ |

### Energy Carriers and Plants

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `carrier_converter_array[].efficiency` | $\eta_{c,t,b}$ | Output per unit input |
| `carrier_converter_array[].ocost` | $o_{c,t,b}$ | Operating cost per unit input (\$/MWh) |
| `carrier_converter_array[].capacity` | $\overline{X}_c$ | Input capacity (MW) |
| `{thermal,hydrogen,ammonia}_storage_array[].emax` | $\overline{E}_k$ | Storage energy (MWh) |
| `plant_array[].pmax` | $\overline{P}_\psi$ | Plant capacity (MW) |
| `plant_array[].n_units`, `commit_coeffs` | $N_\psi$, $a_{\psi,g}$ | Unit count and per-configuration use |
| `plant_array[].uniq_mutex` | — | At most one configuration committed |

### User Constraints and Decision Variables

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `user_constraint_array[].scope` / `daily_sum` | $\mathcal{R}_k$ | Row instances (§5.12) |
| `user_constraint_array[].penalty` | $c^{\text{uc}}_k$ | Soft-row slack price |
| `decision_variable_array[].lower_bound`, `upper_bound` | $\underline{x}_i$, $\overline{x}_i$ | Column bounds |
| `decision_variable_array[].cost`, `cost_type` | $c_i$ | Objective coefficient and weighting |
| `decision_variable_array[].state` | — | SDDP state variable (coarse scopes) |

---

### Gas Network

| JSON Path | Symbol | Description |
|-----------|--------|-------------|
| `options.gas_options.gas_specific_gravity` | $G$ | Gas specific gravity (air = 1, default 0.6) |
| `options.gas_options.gas_temperature` | $T$, $T_f$ | Flowing temperature (K, default 288.15) |
| `options.gas_options.compressibility` | $Z$ | Compressibility factor (default 0.9) |
| `options.gas_options.slp_iterations` | $M$ | SLP passes (monolithic, default 0) |
| `options.gas_options.slp_damping` | $\omega$ | SLP damping (default 0.5) |
| `options.gas_options.slp_proximal_cost` | $\rho$ | Proximal cost on $d^\pm$ (default $10^{-6}$) |
| `gas_node_array[].pmin`, `.pmax` | $\underline{p}_n$, $\bar p_n$ | Pressure band (bar); $\varpi_n \in [\underline{p}_n^2, \bar p_n^2]$ |
| `gas_node_array[].pressure_cost` | $c^{\varpi}_n$ | Cost on $\varpi_n$ (\$/(bar² h)) |
| `gas_node_array[].elevation` | $h$ | Elevation (m) |
| `gas_supply_array[].fmin`, `.fmax` | $\underline{x}_g$, $\bar x_g$ | Injection bounds (km³/h) |
| `gas_supply_array[].cost` | $c_g$ | Gas cost (\$/km³) |
| `gas_supply_array[].volume` | $V_g$ | Stage volume (km³) |
| `gas_demand_array[].load` | $D_d$ | Gas load (km³/h) |
| `gas_demand_array[].fail_cost` | $c^{fail}_d$ | Shedding cost (\$/km³) |
| `gas_pipe_array[].weymouth_k` | $K$ | Weymouth constant (bar²/(km³/h)²) |
| `gas_pipe_array[].length`, `.diameter` | $L$, $D$ | Geometry (km, mm) |
| `gas_pipe_array[].efficiency` | $E$ | Pipeline efficiency (default 0.92) |
| `gas_pipe_array[].elevation_exponent` | $s$ | Elevation exponent |
| `gas_pipe_array[].fmax` | $\bar F$ | Flow capacity (km³/h) |
| `gas_pipe_array[].bidirectional` | — | Signed flow $f \in [-\bar F, \bar F]$ (`none`, `linearized`) |
| `gas_pipe_array[].segments` | $N$ | Number of tangents (default 8) |
| `gas_pipe_array[].reference_flow` | $f_0$ | First-pass reference flow (km³/h) |
| `gas_pipe_array[].linepack_coeff` | $c$ | Line pack per bar (km³/bar) |
| `gas_pipe_array[].linepack_pressure_ref` | $p_r$ | Linearisation pressure (bar) |
| `gas_pipe_array[].linepack_ini` | $L^0_\ell$ | Initial line pack (km³) |
| `gas_compressor_array[].fmax` | $\bar F$ | Throughput capacity (km³/h) |
| `gas_compressor_array[].max_ratio` | $\bar\beta$ | Maximum pressure ratio |
| `gas_compressor_array[].fuel_fraction` | $\gamma^{ff}$ | Fixed fuel fraction |
| `gas_compressor_array[].gamma`, `.alpha` | $\gamma$, $\alpha$ | Saldarriaga fuel parameters |
| `gas_compressor_array[].op_flow`, `.op_ratio`, `.op_suction_pressure` | $\Psi_0$, $\beta_0$, $p_{in,0}$ | Taylor operating point(s) |
| `gas_compressor_array[].power_max` | $\bar P^{el}$ | Electric drive rating (MW) |
| `gas_turbine_array[].heat_rate` | $h_k$ | Fuel per MWh (km³/MWh) |
| `gas_turbine_array[].min_pressure` | $p_k$ | Minimum fuel-gas pressure (bar) |
| `gas_turbine_array[].pressure_band` | $\delta_k$ | Gate band (bar, default 0.5) |
| `gas_turbine_array[].nominal_pressure` | $p^{nom}_k$ | Full-output pressure (bar) |
| `gas_turbine_array[].derate_min_output` | $o_k$ | Output share at `min_pressure` |

## 8. Cross-References

- **[Planning Guide](../planning-guide.md)** — How to set up planning
  problems with stages, scenarios, and expansion options.
- **[Input Data Reference](../input-data.md)** — Complete specification of
  JSON and Parquet input file formats with all supported fields.
- **[Usage Guide](../usage.md)** — How to run the `gtopt` solver, CLI
  flags, and output interpretation.
- **[Contributing Guide](../../CONTRIBUTING.md)** — Code style, testing, and
  contribution guidelines.
- **[Building Guide](../../BUILDING.md)** — Detailed build instructions,
  dependencies, and troubleshooting.
- **[Scripts Guide](../scripts-guide.md)** — Python conversion utilities
  (plp2gtopt, igtopt, pp2gtopt, ts2gtopt, cvs2parquet).
- **[SDDP Solver](../methods/sddp.md)** — Complete SDDP algorithm
  description, convergence criteria, cut sharing, and configuration.
- **[Monolithic Solver](../methods/monolithic.md)** — Default solver
  description, boundary cuts, and equivalence with SDDP.
- **[Cascade Solver](../methods/cascade.md)** — Multi-level hybrid SDDP
  solver with cut inheritance and progressive LP refinement.

---

## 9. References

### FESOP and GTOpt Publications

<a id="ref4"></a>
**[4]** Buitrago Villada, M.P., García Bujanda, C.E., Baeza, E., and
Matus, A.M. (2022). "Optimal Expansion and Reliable Renewable Energy
Integration in Long-Term Planning Using FESOP." *2022 IEEE Kansas Power
and Energy Conference (KPEC)*, pp. 1–6.
DOI: [10.1109/KPEC54747.2022.9814781](https://doi.org/10.1109/KPEC54747.2022.9814781).
Open access: [ResearchGate](https://www.researchgate.net/publication/358423681_Optimal_Expansion_and_Reliable_Renewable_Energy_Integration_in_Long-Term_Planning_Using_FESOP).

> The foundational paper for the FESOP framework on which GTOpt is based.
> Presents results of applying FESOP to analyze optimal expansion of the
> Aysén electric system over a 30-year horizon with four demand growth
> scenarios, demonstrating renewable energy integration with spinning
> reserve requirements and battery storage systems.

<a id="ref5"></a>
**[5]** Pereira-Bonvallet, E., Puschel-Lovengreen, S., Matus, M., and
Moreno, R. (2016). "Optimizing Hydrothermal Scheduling with Non-Convex
Irrigation Constraints: Case on the Chilean Electricity System." *Energy
Procedia*, 87, pp. 132–140.
DOI: [10.1016/j.egypro.2015.12.342](https://doi.org/10.1016/j.egypro.2015.12.342).

> Presents the hydrothermal coordination approach that forms the
> operational planning core of the PLP/FESOP lineage. Demonstrates SDDP-
> based scheduling with non-convex irrigation constraints in the Chilean
> Central Interconnected System (SIC).

<a id="ref6"></a>
**[6]** Benavides, C., Matus, M., Sierra, E., Sepúlveda, R., Ruz, A.M.,
and Gallardo, F. (2019). "Value contribution of solar plants to the
Chilean electric system." *AIP Conference Proceedings* 2126, 170001
(SolarPACES 2018).
DOI: [10.1063/1.5117671](https://doi.org/10.1063/1.5117671).

> Quantifies the value of solar energy in the Chilean National Electric
> System using long-term planning, hydrothermal coordination, and short-
> term operation models — demonstrating the multi-model planning workflow
> that motivated GTOpt's unified approach.

<a id="ref7"></a>
**[7]** Benavides, C., Alvarez, R., Torres, R., Moreno, R., Matus, M.,
Muñoz, D., Gonzalez, J.M., Jiménez-Estévez, G., and Palma-Behnke, R.
(2019). "Capacity payment allocation in hydrothermal power systems with
high shares of renewable energies." *E3S Web of Conferences*, 140, 11008.
DOI: [10.1051/e3sconf/201914011008](https://doi.org/10.1051/e3sconf/201914011008).

> Proposes a capacity valuation framework for variable renewable generation
> in hydrothermal systems, relevant to GTOpt's reserve and capacity
> expansion modeling.

<a id="ref8"></a>
**[8]** Matus, M., Cáceres, N., Puschel-Lovengreen, S., and Moreno, R.
(2015). "Chebyshev based continuous time power system operation approach."
*2015 IEEE Power & Energy Society General Meeting*, pp. 1–5.
DOI: [10.1109/PESGM.2015.7286570](https://doi.org/10.1109/PESGM.2015.7286570).

> Introduces a continuous-time representation for power system operations
> using Chebyshev polynomials, addressing the time-discretization
> challenges that GTOpt handles via its block/stage/scenario hierarchy.

<a id="ref9"></a>
**[9]** Matus, M., Sáez, D., Favley, M., Suazo-Martinez, C., Moya, J.,
Jiménez-Estévez, G., Palma-Behnke, R., Olguín, G., and Jorquera, P.
(2012). "Identification of Critical Spans for Monitoring Systems in
Dynamic Thermal Rating." *IEEE Transactions on Power Delivery*, 27(2),
pp. 1002–1009.
DOI: [10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254).
Open access:
[ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating),
[PDF (Universidad de
Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf).

> Addresses dynamic thermal rating of transmission lines — the real-time
> capacity assessment problem complementary to the long-term transmission
> expansion planning solved by GTOpt.

### Transmission Expansion Planning

<a id="ref1"></a>
**[1]** Romero, R., Monticelli, A., Garcia, A.V., and Haffner, S. (2002).
"Test systems and mathematical models for transmission network expansion
planning." *IEE Proceedings – Generation, Transmission and Distribution*,
149(1), pp. 27–36.
DOI: [10.1049/ip-gtd:20020026](https://doi.org/10.1049/ip-gtd:20020026).

> Defines the standard test systems and LP/MIP mathematical models for
> transmission expansion planning. The DC power flow and transport models
> in GTOpt follow the formulations described in this seminal reference.

<a id="ref2"></a>
**[2]** Romero, R. and Monticelli, A. (1994). "A hierarchical
decomposition approach for transmission network expansion planning."
*IEEE Transactions on Power Systems*, 9(1), pp. 373–380.
DOI: [10.1109/59.317588](https://doi.org/10.1109/59.317588).

> Introduces hierarchical decomposition for large-scale transmission
> expansion, which influenced the multi-stage structure used in GTOpt.

<a id="ref3"></a>
**[3]** Lumbreras, S. and Ramos, A. (2016). "The new challenges to
transmission expansion planning. Survey of recent practice and literature
review." *Electric Power Systems Research*, 134, pp. 19–29.
DOI: [10.1016/j.epsr.2015.10.013](https://doi.org/10.1016/j.epsr.2015.10.013).

> Comprehensive survey of TEP methods covering DC models, transport models,
> multi-stage formulations, and uncertainty representation — all approaches
> implemented in GTOpt.

<a id="ref10"></a>
**[10]** Gonzalez-Romero, I.C., Wogrin, S., and Román, T. (2020).
"Review on generation and transmission expansion co-planning models under
a market environment." *IET Generation, Transmission & Distribution*,
14(6), pp. 931–944.
DOI: [10.1049/iet-gtd.2019.0123](https://doi.org/10.1049/iet-gtd.2019.0123).

> Reviews co-optimization of generation and transmission expansion (the
> core GTEP problem solved by GTOpt), covering LP/MIP formulations,
> decomposition methods, and renewable integration.

### DC Optimal Power Flow

<a id="ref11"></a>
**[11]** Stott, B., Jardim, J., and Alsaç, O. (2009). "DC Power Flow
Revisited." *IEEE Transactions on Power Systems*, 24(3), pp. 1290–1300.
DOI: [10.1109/TPWRS.2009.2021235](https://doi.org/10.1109/TPWRS.2009.2021235).

> The definitive reference on the DC power flow approximation. The
> linearized power flow equations in GTOpt's Kirchhoff constraints
> (§5.6) follow the standard DC model: $f_l = B_l (\theta_a - \theta_b)$
> where $B_l = V^2 / X_l$ is the line susceptance ($V$ and $X_l$ must
> share a consistent unit system — see §5.6).

<a id="ref12"></a>
**[12]** Anderson, P.M. and Fouad, A.A. (2002). *Power Systems Control
and Stability*. 2nd ed. Wiley-IEEE Press. ISBN: 978-0471238621.

> Standard textbook for power system dynamics and stability. The IEEE
> 9-bus and 14-bus test systems used in GTOpt's benchmark cases originate
> from this reference.

### Similar Tools and Comparable Formulations

<a id="ref13"></a>
**[13]** Brown, T., Hörsch, J., and Schlachtberger, D. (2018). "PyPSA:
Python for Power System Analysis." *Journal of Open Research Software*,
6(1), p. 4.
DOI: [10.5334/jors.188](https://doi.org/10.5334/jors.188).

> PyPSA implements a similar LOPF (linear optimal power flow) formulation
> with multi-period investment planning. GTOpt's bus balance, Kirchhoff,
> and storage constraints follow the same mathematical structure, with
> GTOpt additionally supporting hydro cascades and multi-scenario
> stochastic optimization.

<a id="ref14"></a>
**[14]** Jenkins, J.D. and Sepulveda, N.A. (2017). "Enhanced Decision
Support for a Changing Electricity Landscape: The GenX Configurable
Electricity Resource Capacity Expansion Model." MIT Energy Initiative
Working Paper.

> GenX implements a similar capacity expansion formulation in Julia/JuMP.
> Both GenX and GTOpt use LP/MIP with modular capacity additions,
> storage SoC tracking, and representative time periods, though GTOpt
> uses a C++ sparse-matrix assembly for performance.

<a id="ref17"></a>
**[17]** Thurner, L., Scheidler, A., Schäfer, F., Menke, J-H., Dollichon,
J., Meier, F., Meinecke, S., and Braun, M. (2018). "pandapower — An
Open-Source Python Tool for Convenient Modeling, Analysis, and
Optimization of Electric Power Systems." *IEEE Transactions on Power
Systems*, 33(6), pp. 6510–6521.
DOI: [10.1109/TPWRS.2018.2829021](https://doi.org/10.1109/TPWRS.2018.2829021).

> pandapower is a Python-based power system analysis tool supporting AC and
> DC power flow, optimal power flow (OPF), and short-circuit analysis. It
> is used by GTOpt's `pp2gtopt` converter to import pandapower network
> models into GTOpt format, and by the `gtopt_compare` validation script to
> provide a reference DC OPF solution for benchmarking GTOpt results on
> standard IEEE test cases (4-bus, 9-bus, 14-bus, 30-bus, 57-bus).

### Storage Self-Discharge Data

<a id="ref18"></a>
**[18]** Battery University (Cadex Electronics). "BU-802b: What does
Elevated Self-discharge Do?"
URL: [https://batteryuniversity.com/article/elevating-self-discharge](https://batteryuniversity.com/article/elevating-self-discharge).

> Li-ion: ≈ 5 % self-discharge in the first 24 h, then 1–2 %/month, plus
> ≈ 3 %/month consumed by the protection circuit; self-discharge roughly
> doubles per +10 °C.  Basis (with [[19]](#ref19)) of gtopt's default
> battery `annual_standing_loss` of 2 %/month (cell only).

<a id="ref19"></a>
**[19]** Wikipedia. "Self-discharge" (table of self-discharge rates by
chemistry).
URL: [https://en.wikipedia.org/wiki/Self-discharge](https://en.wikipedia.org/wiki/Self-discharge).

> Lists lithium-ion cells at 2–3 %/month at room temperature.

### Storage Charge/Discharge Exclusivity

<a id="ref51"></a>
**[51]** Prat, E., Lusby, R.M., and Pinson, P. (2025). "Sufficient A
Priori Conditions for the Linear Relaxation of the Energy Storage
Scheduling Problem." arXiv:2508.12999.
URL: [https://arxiv.org/abs/2508.12999](https://arxiv.org/abs/2508.12999).

> Conditions under which dropping $p^c p^d = 0$ is exact or inexact with
> efficiency losses and negative prices (Corollaries 1–2, Lemma 1,
> Theorems 1–3).  Basis of gtopt's simultaneity check and test cases.

<a id="ref52"></a>
**[52]** Elgersma, M.B., Morales-España, G., Aardal, K.I., Helistö, N.,
Kiviluoma, J., and de Weerdt, M.M. (2024). "Tight MIP Formulations for
Optimal Operation and Investment of Storage Including Reserves."
arXiv:2411.17484.
URL: [https://arxiv.org/abs/2411.17484](https://arxiv.org/abs/2411.17484).

> Single-period convex hull of storage operation with a charge/discharge
> binary (TO-MIP): power envelope plus the SoC facets used by
> `battery_energy_envelope`.

<a id="ref53"></a>
**[53]** Morales, J.M. (2025). "Linear and Second-order-cone Valid
Inequalities for Problems with Storage." arXiv:2506.21470.
URL: [https://arxiv.org/abs/2506.21470](https://arxiv.org/abs/2506.21470).

> Multi-period facets of the convex hull of storage operation with
> complementarity, generalising the single-period ones; tested on
> negative-price arbitrage.

<a id="ref54"></a>
**[54]** Al Taha, F., and Bitar, E. (2024). "When are Lossy Energy
Storage Optimization Models Convex?" arXiv:2403.14010.
URL: [https://arxiv.org/abs/2403.14010](https://arxiv.org/abs/2403.14010).

> SoC-only reformulation of lossy storage (no separate charge/discharge
> powers) with an always-convex feasible set and sufficient conditions
> for a convex objective.  Basis of `battery_flow_mode = single`.

<a id="ref55"></a>
**[55]** Duan, C., Jiang, L., Fang, W., Wen, X., and Liu, J. (2016).
"Improved Sufficient Conditions for Exact Convex Relaxation of
Storage-Concerned ED." arXiv:1603.07875.
URL: [https://arxiv.org/abs/1603.07875](https://arxiv.org/abs/1603.07875).

> Less conservative sufficient conditions under which dropping the
> charge/discharge complementarity in economic dispatch is exact.

### Ancillary Services (CEN Chile)

<a id="ref20"></a>
**[20]** Coordinador Eléctrico Nacional (2026). "Minuta GM-DPRO Nº05-2026:
Modelación y Asignación de SSCC de Control de Frecuencia (ISSCC 2026)."
URL: [https://www.coordinador.cl/wp-content/uploads/2026/06/Minuta_GM-DPRO_No05-2026_Modelacion_y_Asignacion_de_SSCC_CF-ISSCC2026.pdf](https://www.coordinador.cl/wp-content/uploads/2026/06/Minuta_GM-DPRO_No05-2026_Modelacion_y_Asignacion_de_SSCC_CF-ISSCC2026.pdf).

> Anexo A: provision model (A.1)–(A.24); Anexo B: inertia (B.1) and the
> CPF requirement planes (B.2)–(B.4).

<a id="ref21"></a>
**[21]** Coordinador Eléctrico Nacional (2021). "Minuta GM Nº35-2021:
Modelación y Asignación de Servicios Complementarios de Control de
Frecuencia (ISSCC 2022)."

> First minuta to regress the requirement on total generation
> ("variable directa del problema de optimización").

<a id="ref22"></a>
**[22]** Coordinador Eléctrico Nacional (2020). "Minuta GM Nº34-2020:
Modelación y Asignación de Servicios Complementarios de Control de
Frecuencia (ISSCC 2021)."

> Regresses the requirement on demand, "un dato de entrada al problema
> de optimización": the exogenous criterion gtopt uses by default.

### Solvers

<a id="ref15"></a>
**[15]** Forrest, J.J. and Lougee-Heimer, R. (2005). "CBC User Guide."
In *Emerging Theory, Methods, and Applications*, INFORMS, pp. 257–277.
DOI: [10.1287/educ.1053.0020](https://doi.org/10.1287/educ.1053.0020).

> Documents the COIN-OR CBC (Coin-or Branch and Cut) solver used as
> gtopt's default MIP solver. CLP (COIN-OR Linear Programming) is used
> for pure LP problems.

### LNG Terminals (§5.14)

<a id="ref56"></a>
**[56]** Goel, V., Furman, K.C., Song, J.-H., and El-Bakry, A.S.
(2012). "Large neighborhood search for LNG inventory routing."
*Journal of Heuristics*, 18(6), pp. 821–848.
DOI: [10.1007/s10732-012-9206-6](https://doi.org/10.1007/s10732-012-9206-6).

<a id="ref57"></a>
**[57]** Rakke, J.G., Stålhane, M., Moe, C.R., Christiansen, M.,
Andersson, H., Fagerholt, K., and Norstad, I. (2011). "A rolling
horizon heuristic for creating a liquefied natural gas annual delivery
program." *Transportation Research Part C*, 19(5), pp. 896–911.
DOI: [10.1016/j.trc.2010.09.006](https://doi.org/10.1016/j.trc.2010.09.006).

<a id="ref58"></a>
**[58]** Comisión Nacional de Energía (2021). *Norma Técnica para la
Programación y Coordinación de la Operación de Unidades que Utilicen
GNL Regasificado* (NT GNL), October 2021, Arts. 5-15 to 5-18.
[cne.cl](https://www.cne.cl/wp-content/uploads/2021/10/NT-GNL-Oct-2021.pdf).

<a id="ref59"></a>
**[59]** Ason, A. (2022). *Price reviews and arbitrations in Asian
LNG markets: the impact of the COVID-19 pandemic*, OIES Paper NG 175,
Oxford Institute for Energy Studies (take-or-pay, DQT, 2020
rescheduling and diversions); Finizio, S.P. (2019). "LNG disputes",
in *The Guide to Energy Arbitrations*, 3rd ed., Global Arbitration
Review, ch. 14 (DES / FOB diversion and profit sharing).
[oxfordenergy.org](https://www.oxfordenergy.org/publications/).

### Natural-Gas Networks (§5.19)

<a id="ref23"></a>
**[23]** De Wolf, D. and Smeers, Y. (2000). "The Gas Transmission
Problem Solved by an Extension of the Simplex Algorithm." *Management
Science*, 46(11), pp. 1454–1465.
DOI: [10.1287/mnsc.46.11.1454.12087](https://doi.org/10.1287/mnsc.46.11.1454.12087).

> Weymouth equation in squared pressure; also the origin of the Belgian
> network used by `cases/gas_belgian_a1_radial` and
> `cases/gas_hu_ryan_24b20n`.

<a id="ref24"></a>
**[24]** Menon, E.S. (2005). *Gas Pipeline Hydraulics*. CRC Press, Boca
Raton. DOI: [10.1201/9781420038224](https://doi.org/10.1201/9781420038224).

> SI Weymouth equation (eq. 2.62) behind the default `weymouth_k`, and
> the elevation correction (§2.9).

<a id="ref25"></a>
**[25]** Saldarriaga Cortés, C.A. (2018). *Planeamiento Integrado de
Sistemas Energéticos: Un Enfoque Estocástico Multietapa*. Doctoral
thesis (Doctorado en Ingeniería), Universidad Tecnológica de Pereira,
Colombia. Advisor: H. Salazar Isaza. Submitted 29 Nov. 2018 (title
page); repository record dated 2019.
URL: [https://hdl.handle.net/11059/10887](https://hdl.handle.net/11059/10887).

> Compressor fuel $LC = \gamma(\beta^\alpha - 1)\Psi$ and its Taylor
> plane (eqs. 2.70–2.72), the "3–5 % of the compressed gas" check, and
> the pipe chain of Fig. 2.2(b) (`cases/gas_saldarriaga_fig2_2`).

<a id="ref26"></a>
**[26]** Schmidt, M., Aßmann, D., Burlacu, R., Humpola, J., Joormann, I.,
Kanelakis, N., Koch, T., Oucherif, D., Pfetsch, M.E., Schewe, L.,
Schwarz, R., and Sirvent, M. (2017). "GasLib—A Library of Gas Network
Instances." *Data*, 2(4), 40.
DOI: [10.3390/data2040040](https://doi.org/10.3390/data2040040).
Data: [https://gaslib.zib.de](https://gaslib.zib.de), CC BY 3.0.

<a id="ref27"></a>
**[27]** Pfetsch, M.E., Fügenschuh, A., Geißler, B., et al. (2015).
"Validation of Nominations in Gas Network Optimization: Models, Methods,
and Solutions." *Optimization Methods and Software*, 30(1), pp. 15–53.
DOI: [10.1080/10556788.2014.888426](https://doi.org/10.1080/10556788.2014.888426).
Earlier version: ZIB-Report 12-41 (2012), the citation the GasLib file
headers require.

<a id="ref28"></a>
**[28]** Bent, R., Sundar, K., et al. *GasModels.jl* — steady-state gas
network optimization in Julia/JuMP. Los Alamos National Laboratory,
MICOT LA-CC-13-108, BSD-3-Clause.
URL: [https://github.com/lanl-ansi/GasModels.jl](https://github.com/lanl-ansi/GasModels.jl).
Companion: *GasPowerModels.jl*,
[https://github.com/lanl-ansi/GasPowerModels.jl](https://github.com/lanl-ansi/GasPowerModels.jl).

> Source of `case-6` (`cases/gas_case6`) and of the Belgian `A1` data.

<a id="ref29"></a>
**[29]** Hu, D. (2019). "Datasets for reliability unit commitment to
manage natural gas cost in power system operations." Mendeley Data, V1,
CC BY 4.0. DOI: [10.17632/ynb88g67xy.1](https://doi.org/10.17632/ynb88g67xy.1).
Related paper: Hu, D. and Ryan, S.M. (2019). "Stochastic vs.
deterministic scheduling of a combined natural gas and power system with
uncertain wind energy." *Int. J. Electrical Power & Energy Systems*,
108, pp. 303–313.
DOI: [10.1016/j.ijepes.2018.12.047](https://doi.org/10.1016/j.ijepes.2018.12.047).

<a id="ref30"></a>
**[30]** Ratha, A., Schwele, A., Kazempour, J., Pinson, P., Shariat
Torbaghan, S., and Virag, A. (2020). "Affine Policies for Flexibility
Provision by Natural Gas Networks to Power Systems." *Electric Power
Systems Research*, 189, 106565.
DOI: [10.1016/j.epsr.2020.106565](https://doi.org/10.1016/j.epsr.2020.106565).
Data: Zenodo, CC BY 4.0,
DOI: [10.5281/zenodo.3755120](https://doi.org/10.5281/zenodo.3755120).

<a id="ref31"></a>
**[31]** Ordoudis, C., Pinson, P., and Morales, J.M. (2019). "An
Integrated Market for Electricity and Natural Gas Systems with
Stochastic Power Producers." *European Journal of Operational
Research*, 272(2), pp. 642–654.
DOI: [10.1016/j.ejor.2018.06.036](https://doi.org/10.1016/j.ejor.2018.06.036).
Data: DOI [10.5281/zenodo.1174979](https://doi.org/10.5281/zenodo.1174979).

> Origin of the IEEE-24 / 12-node gas system that [[30]](#ref30) extends.

<a id="ref32"></a>
**[32]** Tomasgard, A., Rømo, F., Fodstad, M., and Midthun, K. (2007).
"Optimization Models for the Natural Gas Value Chain." In *Geometric
Modelling, Numerical Simulation, and Optimization*, Springer,
pp. 521–558.
DOI: [10.1007/978-3-540-68783-2_16](https://doi.org/10.1007/978-3-540-68783-2_16).

> Tangent-plane outer approximation of the Weymouth equation in an LP.

<a id="ref33"></a>
**[33]** Akinbode, O.W., and Hedman, K.W. (2013). "Fictitious losses in
the DCOPF with a piecewise linear approximation of losses." *IEEE PES
General Meeting*.
DOI: [10.1109/PESMG.2013.6672235](https://doi.org/10.1109/PESMG.2013.6672235).

> Out-of-order segment fill creates fictitious losses at non-positive
> LMPs.

<a id="ref34"></a>
**[34]** Coffrin, C., Van Hentenryck, P., and Bent, R. (2012).
"Approximating line losses and apparent power in AC power flow
linearizations." *IEEE PES General Meeting*.
DOI: [10.1109/PESGM.2012.6345342](https://doi.org/10.1109/PESGM.2012.6345342).

> Directed end flows $p_{ij}, p_{ji}$ with the thermal limit at both
> ends (PowerModels lossy DC models).

<a id="ref35"></a>
**[35]** Neumann, F., Hagenmeyer, V., and Brown, T. (2022). "Assessments
of linear power flow and transmission loss approximations in coordinated
capacity expansion problems." *Applied Energy*, 314, 118859.
DOI: [10.1016/j.apenergy.2022.118859](https://doi.org/10.1016/j.apenergy.2022.118859).

> Loss cap $`\psi \le r\,\overline{P}^2`$ and the capacity constraint
> $|p| + \psi \le \overline{P}$ (implemented in PyPSA).

<a id="ref36"></a>
**[36]** Tosatto, A., Weckesser, T., and Chatzivasileiadis, S. (2020).
"Market Integration of HVDC Lines: Internalizing HVDC Losses in Market
Clearing." *IEEE Trans. Power Systems*, 35(1), pp. 451–461.
DOI: [10.1109/TPWRS.2019.2932184](https://doi.org/10.1109/TPWRS.2019.2932184).

> With split loss allocation the relaxation is exact iff
> $\tfrac12(\pi_a + \pi_b) > 0$.

<a id="ref37"></a>
**[37]** Litvinov, E., Zheng, T., Rosenwald, G., and Shamsollahi, P.
(2004). "Marginal Loss Modeling in LMP Calculation." *IEEE Trans. Power
Systems*, 19(2), pp. 880–888.
DOI: [10.1109/TPWRS.2004.825894](https://doi.org/10.1109/TPWRS.2004.825894).

> LMP split into energy, loss and congestion components with marginal
> loss factors; the `sending` limit dual is the congestion component
> with the loss referred to the sending-end injection.

<a id="ref38"></a>
**[38]** IEEE Std 738-2012. "IEEE Standard for Calculating the
Current-Temperature Relationship of Bare Overhead Conductors." IEEE,
2013.
DOI: [10.1109/IEEESTD.2013.6692858](https://doi.org/10.1109/IEEESTD.2013.6692858).

> Steady-state heat balance used for the per-span DLR rating.

<a id="ref39"></a>
**[39]** U.S. Department of Energy (2014). Smart Grid Demonstration
Program topical report on dynamic line rating.
[PDF](https://www.energy.gov/sites/prod/files/2016/10/f34/SGDP_Transmission_DLR_Topical_Report_04-25-14.pdf).

<a id="ref40"></a>
**[40]** Oncor Electric Delivery (2014). Dynamic line rating case study,
SmartGrid.gov.
[PDF](https://smartgrid.gov:443/files/documents/Oncor_DLR_Case_Study_05-20-14_FINAL.pdf).

<a id="ref41"></a>
**[41]** Idaho National Laboratory. Dynamic line rating field
experience (incl. AltaLink), OSTI 1375207.
[Link](https://www.osti.gov/servlets/purl/1375207).

<a id="ref42"></a>
**[42]** EPRI (2025). Product 3002031444 on dynamic line rating.
[Link](https://restservice.epri.com/publicdownload/000000003002031444/0/Product).

<a id="ref43"></a>
**[43]** ISO New England. Planning Procedure 7, capacity rating
procedures.
[PDF](https://www.iso-ne.com/static-assets/documents/rules_proceds/isone_plan/pp07/capacity_rating_procedures.pdf).

<a id="ref44"></a>
**[44]** NYISO (2020). NYTO 2019 tie-line ratings report.
[PDF](https://www.nyiso.com/documents/20142/1402024/NYTO-2019-Tie-Line-Report-V01-2020-January-9.pdf/7029e9e9-3f76-5355-5646-8b1f18699750).

> [39]–[44]: DLR gains reported in practice and emergency-rating
> practice, behind the `max_overload_ratio` default.

<a id="ref45"></a>
**[45]** Zimmerman, R.D., Murillo-Sánchez, C.E., and Thomas, R.J.
(2011). "MATPOWER: Steady-State Operations, Planning, and Analysis Tools
for Power Systems Research and Education." *IEEE Trans. Power Systems*,
26(1), pp. 12–19.
DOI: [10.1109/TPWRS.2010.2051168](https://doi.org/10.1109/TPWRS.2010.2051168).

<a id="ref46"></a>
**[46]** Coffrin, C., Bent, R., Sundar, K., Ng, Y., and Lubin, M. (2018).
"PowerModels.jl: An Open-Source Framework for Exploring Power Flow
Formulations." *Power Systems Computation Conference (PSCC)*.
DOI: [10.23919/PSCC.2018.8442948](https://doi.org/10.23919/PSCC.2018.8442948).

<a id="ref47"></a>
**[47]** Coffrin, C., and Van Hentenryck, P. (2014). "A Linear-Programming
Approximation of AC Power Flows." *INFORMS Journal on Computing*, 26(4),
pp. 718–734.
DOI: [10.1287/ijoc.2014.0594](https://doi.org/10.1287/ijoc.2014.0594).

> [45]–[47]: thermal-limit conventions that `line_thermal_limit_mode`
> reproduces (see "Validation against literature").

<a id="ref48"></a>
**[48]** Franco, J.F., Rider, M.J., Lavorato, M., and Romero, R. (2013).
"A mixed-integer LP model for the reconfiguration of radial electric
distribution systems considering distributed generation." *Electric
Power Systems Research*, 97, pp. 51–60.
DOI: [10.1016/j.epsr.2012.12.005](https://doi.org/10.1016/j.epsr.2012.12.005).

<a id="ref49"></a>
**[49]** Lavorato, M., Franco, J.F., Rider, M.J., and Romero, R. (2012).
"Imposing Radiality Constraints in Distribution System Optimization
Problems." *IEEE Trans. Power Systems*, 27(1), pp. 172–180.
DOI: [10.1109/TPWRS.2011.2161349](https://doi.org/10.1109/TPWRS.2011.2161349).

<a id="ref50"></a>
**[50]** Cortés, P., Tabares, A., Franco, F., Rodríguez, A.X., and
Álvarez-Martínez, D. (2024, v3 2025). "Integrating and Comparing
Radiality Constraints for Optimized Distribution System
Reconfiguration." arXiv preprint
[2411.11596](https://arxiv.org/abs/2411.11596) (not peer reviewed).

> [48]–[50]: the LinDistFlow reactive-loss guard and the radiality
> forms (`ldf_q_loss_segments`, `ldf_radiality_form`).

<a id="ref60"></a>
**[60]** Jooshaki, M., Abbaspour, A., Fotuhi-Firuzabad, M., Muñoz-Delgado,
G., Contreras, J., Lehtonen, M., and Arroyo, J.M. (2020). "Linear
Formulations for Topology-Variable-Based Distribution System Reliability
Assessment Considering Switching Interruptions." *IEEE Trans. Smart
Grid*, 11(5), pp. 4032–4043.
DOI: [10.1109/TSG.2020.2991661](https://doi.org/10.1109/TSG.2020.2991661).
Author manuscript:
[Aalto ACRIS](https://acris.aalto.fi/ws/portalfiles/portal/51572661/ELEC_Jooshaki_etal_Linear_Formulations_IEEETraSmaGri_11_2020_authoracceptedmanuscript.pdf).

<a id="ref61"></a>
**[61]** Jooshaki, M., Karimi-Arpanahi, S., Lehtonen, M., Millar, R.,
and Fotuhi-Firuzabad, M. (2020). "Reliability-Oriented Electricity
Distribution System Switch and Tie Line Optimization." *IEEE Access*, 8,
pp. 130967–130978 (CC BY).
DOI: [10.1109/ACCESS.2020.3009827](https://doi.org/10.1109/ACCESS.2020.3009827).
[Aalto ACRIS](https://acris.aalto.fi/ws/portalfiles/portal/45071547/Jooshaki_Reliability_oriented_IEEEAccess.pdf).

> [60]–[61]: the distribution reliability indices
> (`reliability_mode`, `ReliabilityZone`).

### Classification and Surveys

<a id="ref16"></a>
**[16]** Mahdavi, M., Antunez, C.S., Ajalli, M., and Romero, R. (2019).
"Transmission Expansion Planning: Literature Review and Classification."
*IEEE Systems Journal*, 13(3), pp. 3129–3140.
DOI: [10.1109/JSYST.2018.2871793](https://doi.org/10.1109/JSYST.2018.2871793).

> Systematic classification of TEP literature covering mathematical
> models, solution methods, and uncertainty handling — provides context
> for GTOpt's position in the GTEP landscape.

---

## Appendix A: LP Problem Size Estimates

For a system with $N$ buses, $G$ generators, $D$ demands, $L$ lines,
$E$ batteries, $P$ pumps, $\tau$ LNG terminals, $Z^R$ reserve zones,
$Z^H$ inertia zones, and $B$ blocks per stage over $T$ stages and $S$ scenarios:

| Quantity | Approximate count |
|----------|------------------|
| **Operational variables** | $(G + 2D + 2L + 3E + N) \times S \times T \times B$ |
| **Pump variables** | $P \times S \times T \times B$ (pump flow) |
| **LNG terminal variables** | $3\tau \times S \times T \times B$ (volume, delivery, vent) |
| **Reserve variables** | $Z^R \times S \times T \times B$ (shortage slack) |
| **Inertia variables** | $Z^H \times S \times T \times B$ (shortage slack) |
| **UC variables** | $3 \times \lvert\mathcal{UC}\rvert \times S \times T \times B$ (u/v/w) |
| **Investment variables** | $(G + D + L + E) \times T$ |
| **Bus balance constraints** | $N \times S \times T \times B$ |
| **Kirchhoff constraints** | $L \times S \times T \times B$ (if DC OPF) |
| **SoC balance constraints** | $E \times S \times T \times B$ |
| **LNG tank balance constraints** | $\tau \times S \times T \times B$ |
| **Pump coupling constraints** | $P \times S \times T \times B$ |
| **Reserve constraints** | $Z^R \times S \times T \times B$ |
| **Inertia constraints** | $Z^H \times S \times T \times B$ |
| **Capacity constraints** | $(G + D + L + E) \times T$ |

The LP is assembled in compressed sparse column (CSC) format via the
`FlatLinearProblem` class and passed to the configured solver backend
(CBC/CLP/HiGHS/CPLEX) [[15]](#ref15).

---

*Document generated from the GTOpt source code. See the C++ implementation
in `source/*_lp.cpp` and `include/gtopt/*_lp.hpp` for the canonical
formulation. For the theoretical background, see [Section 9: References](#9-references).*

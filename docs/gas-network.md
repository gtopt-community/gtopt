# Gas Network — User Guide

gtopt models a steady-state natural-gas transmission network inside the
same LP as the power system.  Gas-fired units draw their fuel from gas
nodes, pipes follow the Weymouth equation in squared pressure,
compressors raise the pressure at the cost of fuel or electric power,
pipes can store gas (line pack), and the balance duals are nodal gas
prices.

- Formulation: [mathematical-formulation.md §5.19](formulation/mathematical-formulation.md)
  (white paper: [`sections/gas_network.tex`](white_paper/sections/gas_network.tex)).
- JSON fields: [input-data.md §3.27](input-data.md).
- Converter: [gasnet2gtopt](scripts/gasnet2gtopt.md).

The other fuel logistics are separate carriers, never mixed with gas or
LNG: diesel ([input-data.md §3.38](input-data.md)), coal (§3.39) and
fuel oil N°6 (§3.42) move on their own node / tank / route / supply /
demand / generator-link families — see
[Energy carrier elements](elements/carriers.md).

## Elements

| Element | JSON array | Role |
|---------|------------|------|
| `GasNode` | `gas_node_array` | Squared pressure π = p² in [pmin², pmax²] and a gas balance per block; dual = gas price [$/km³] |
| `GasSupply` | `gas_supply_array` | Field, pipeline import or LNG regasification; rate bounds, cost, optional stage volume |
| `LngTerminal` | `lng_terminal_array` | LNG tank (ships, boil-off, room bound); with `gas_node` its send-out `regas` drains the tank into the node balance |
| `GasDemand` | `gas_demand_array` | Non-power load with optional priced shedding |
| `GasPipe` | `gas_pipe_array` | Weymouth pipe: `radial` tangents, `linearized` (meshed, SLP) or `none` (capacity only); elevation; line pack |
| `GasCompressor` | `gas_compressor_array` | Ratio bound, bypass, fuel `none` / `fixed_fraction` / `saldarriaga`, gas or electric drive; booster or open valve |
| `GasTurbine` | `gas_turbine_array` | Links a `Generator` to its delivery node: heat-rate fuel, minimum-pressure gate, derate |

## User constraints (PAMPL)

**Warning: user constraints can break the LP.**  A user row can bring
numerical problems (coefficients of very different size, mixed units),
singularity or degeneracy (rows that repeat or depend on the built-in
balances) and infeasibility.  Before adding one:

1. write it in physical units and let gtopt scale the columns;
2. prefer an inequality, and never restate a balance the model has;
3. make it soft with a `penalty` in the range of the other costs;
4. test on a small case and check the `LP_QUALITY` lines and kappa.

See
[User constraints in LP numerics](methods/lp-numerics.md#68-user-constraints)
for the reasons and a real incident.

Every gas element is addressable from user constraints and PAMPL
files — LP attributes (`gas_node.pi`, `gas_supply.flow`,
`gas_demand.fail` / `served`, `gas_pipe.flow` / `flow_in` / `flow_out`
/ `linepack`, `gas_compressor.flow` / `fuel` / `power`,
`gas_turbine.generation` / `fuel`), input parameters (`gas_supply.fmax`,
`gas_turbine.heat_rate`, …) and `sum(<class>(all : type = '…'))`
filters on `type` and the node uids.  Full list:
[user-constraints.md §3](user-constraints.md#3-element-types-and-attributes).

```text
# take-or-pay: at least 40 km³/h from the LNG regas terminals
sum(gas_supply(all : type = 'lng_regas').flow) >= 40
# fuel cap of one plant, in gas units
gas_turbine('G_T_gas').fuel <= 100
```

## Choosing the pipe model

- **Radial network (tree)**: keep the default `weymouth_mode: radial`.
  The tangent outer approximation is exact up to `K (fmax/2N)²` bar²
  unless an upper pressure bound downstream binds.  Check
  `GasPipe/pressure_error_sol`; gtopt warns above 0.1 bar.
- **Meshed network**: set `weymouth_mode: linearized` (preferably with
  `linearization: tangent`) and `options.gas_options.slp_iterations`
  (e.g. 100).  The sequential LP converges to a point satisfying the
  exact Weymouth equations (a stationary point; global optimality is
  not certified).  The SLP runs with the monolithic method only.  With
  unit commitment the MIP is re-solved at the settled flows; when plan
  and flows do not settle, the run is reported as not proven optimal.
- **Delivery through a parallel system** that would close a loop:
  `weymouth_mode: none` (a capacity-only arc).

### Flow direction (`bidirectional`)

| `weymouth_mode` | `bidirectional` unset | `true` | `false` |
|-----------------|-----------------------|--------|---------|
| `none` | one-way a → b, f ∈ [0, fmax] | signed f ∈ [−fmax, fmax] | one-way |
| `linearized` | signed f ∈ [−fmax, fmax] | signed | one-way |
| `radial` | one-way a → b | rejected | one-way |

- A `none` pipe is one-way by default: it models a directed transfer
  (the `gasnet2gtopt` GasTransfer from → to).  A distribution pipe fed
  from both ends (LNG stations or sources mid-network) needs
  `bidirectional: true`: one signed flow column per block, positive
  a → b and negative b → a, sharing the one capacity `fmax`.  No
  manual reverse arc is needed (#1157); a single column also
  cannot circulate gas around a forward / reverse pair.  Pipes carry no
  flow cost, so |f| needs no split into a pair.
- `radial` pipes keep a fixed direction: the tangent rows bound
  π_a − π_b ≥ K f² for f ≥ 0 only.  With a free sign the Weymouth
  equation π_a − π_b = K f|f| is non-convex and an exact model needs a
  direction binary per pipe and block (a MIP, and a commitment-like
  integer under SDDP), so gtopt rejects `bidirectional: true` there.
  For a pipe whose direction is not known, use `linearized`: its
  equality π_a − e^s π_b = c f with c = K_e|f₀| ≥ 0 lets the sign of
  the pressure difference set the sign of the flow, and the SLP
  re-linearises at the flow found.
- `validate_planning` warns (one message) about `none` pipes with
  `bidirectional` unset and no reverse arc (a pipe or compressor b → a)
  whose gas network has a loop or is fed at more than one node
  (GasSupply / LngTerminal send-out).  Set `bidirectional: true`, or
  `false` to keep the pipe one-way and silence the warning.
- Outputs and PAMPL: `GasPipe/flow_sol` and `gas_pipe('P').flow` are
  signed for a bidirectional pipe.

## Practical notes

- Set a tiny negative `pressure_cost` (−1e-4) on the nodes to select the
  highest-pressure solution among equal-cost ones.
- A plant with `min_pressure` keeps its delivery node at least at
  `(min_pressure − pressure_band)²` even when off (an LP cannot switch
  the gate off); drop `min_pressure` where the node cannot reach it.
- Line pack is a stock on the common storage base (`StorageLP`):
  carried from stage to stage and across phases (an SDDP state
  variable), closed at the horizon's last stage with at least
  `linepack_ini` (`linepack_cyclic`, default true; `false` for
  multi-day outage studies lets it be drawn down).
- An LNG tank is an `LngTerminal` (formulation §5.14).  It models
  regasification limits (`sendout_min` / `sendout_max`, enforced by
  default via `enforce_sendout`), ship cargoes with the hard room bound
  (`delivery_mode: arrival`) and optional spot cargoes
  (`spot_cargo_volume`, `spot_cargo_max`, `spot_cost`, `spot_integer`,
  `spot_annual_max`).  Attach it to the network with `gas_node`: its
  send-out `regas` [m³ LNG/h] (the vaporizers) then drains the tank and
  injects `(1 − regas_fuel_share) · regas_factor · regas` [km³/h] into
  that node's gas balance (`regas_factor` default 0.6 km³ of gas per m³
  of LNG, i.e. 1 m³ LNG ≈ 600 Sm³; `regas_fuel_share` default 0 for
  seawater vaporizers, 0.015–0.02 for submerged-combustion ones).
  `sendout_max` is the vaporizer capacity (shared with any generator
  linked directly to the tank; its dual `sendout_dual` is the regas
  rent); the send-out has no cost (the gas is priced on the ship,
  `delivery_cost` / `spot_cost`); what the plants and the network
  cannot take goes out by the terminal's `surplus_mode` (`hard`:
  infeasible, `reroute`: the cargo is sold for its net-back
  `diversion_value`, `flare`: a flare column **at this gas node**, in
  km³/h, O&M `flare_cost` default 1.1/0.6 \$/km³, `flare_capacity`
  default 12 km³/h = 20 m³ LNG/h; flare mode requires `gas_node`).  The
  flare sits downstream of the vaporizers, so gas flared plus gas sent
  out never exceeds the vaporizer capacity.  Flare and regasification
  emissions (CO₂, CH₄ incl. the terminal fugitive methane, 0.018 % of
  the throughput) are only reported.  Outputs:
  `LngTerminal/regas_sol` [m³/h], `LngTerminal/gas_injection_sol`
  [km³/h], `LngTerminal/flare_sol` [km³/h],
  `LngTerminal/regas_{co2,ch4,co2e}_sol` [t]; PAMPL
  `lng_terminal('T').regas`, `.flare`.  Do not also model the same
  regasification as a `GasSupply` of type `lng_regas` at that node:
  validation rejects it (the gas would be counted twice).  A
  `GasSupply` with `type: lng_regas` (and a stage `volume`) remains the
  model of a regasification source without tank data.  The value of
  stored gas, take-or-pay floors (`Fuel.min_offtake`) and what is still
  not modelled are in formulation §5.14.

  ```json
  "lng_terminal_array": [
    {"uid": 1, "name": "GNL", "gas_node": "TERM", "regas_factor": 0.6,
     "emin": 0, "emax": 10000, "eini": 3000, "sendout_max": 100,
     "delivery": [0, 8000, 0], "delivery_mode": "arrival",
     "use_state_variable": true}
  ]
  ```

  Example case: [`lng_gasnode_2n`](../cases/lng_gasnode_2n/).

## Benchmark cases

All cases except `gas_cc_renca227_*` are under `cases/` and run in CTest
(`add_e2e_case`); the
benchmark and literature groups are also re-solved by
`scripts/gasnet2gtopt/tests/test_gtopt_integration.py`.

| Case | Source | Licence | Reference |
|------|--------|---------|-----------|
| `gas_saldarriaga_fig2_2` | Saldarriaga, PhD thesis, UTP 2018, Fig. 2.2(b) [[1]](#s1) | numeric data only | Published pressures within 0.05 bar; independent LP |
| `gas_gaslib11_radial` | GasLib-11, ZIB [[2]](#s2) | CC BY 3.0 | Independent LP |
| `gas_belgian_a1_radial` | De Wolf & Smeers (2000) [[3]](#s3), via GasModels.jl `A1.m` [[4]](#s4) | BSD-3 (GasModels) | Independent LP |
| `gas_case6`, `gas_case6_meshed` | GasModels.jl `case-6-no-power-limits.m` [[4]](#s4) | BSD-3 | Published exact optimum −253.683 |
| `gas_dewolf_belgium` | De Wolf & Smeers (2000) [[3]](#s3), tables via GAMS / MINLPLib `gastrans` [[8]](#s8) | numeric data only | **Published optimum 89.08584** (MINLPLib best known), reached exactly |
| `gas_dewolf_belgium_fixed` | Bakhouya & De Wolf, Tables 2–5 [[9]](#s9) | numeric data only | **Published flows** (exact) and pressures (19/22 within 0.06 bar, see README) |
| `gas_dewolf_belgium_lng` | as `gas_dewolf_belgium`, Zeebrugge as an `LngTerminal` | numeric data only | Published optimum through the LNG path (**pending** `LngTerminal.gas_node`) |
| `gas_liu_iegs_6b7n` | Liu et al. (2023), IEGS-6-7 [[10]](#s10) | numeric data only | **13 published dispatch objectives** within 0.05 $ |
| `gas_hu_ryan_6b7n`, `gas_hu_ryan_24b20n` | Hu, Mendeley Data [[5]](#s5) | CC BY 4.0 | Independent tangent LP and exact NLP |
| `gas_ratha_24el_12ng` | Ratha et al., Zenodo [[6]](#s6) (system of Ordoudis et al. [[7]](#s7)) | CC BY 4.0 | Independent SLP, exact-NLP polish |
| `gas_elevation_chain` | synthetic | repository | Closed-form pressures |
| `gas_mini3`, `gas_cmp_*`, `gas_lp_*`, `gas_plant_*` | synthetic (`gasnet2gtopt` tiny cases) | repository | Independent LP |
| `gas_cc_renca227_*` | stylised central-Chile network (plausible values, not real data) | external case repository | Native vs legacy LP |

The Hu & Ryan and Ratha coupled cases are LP reductions of the
published data (unit commitment relaxed, deterministic wind, storage as
a capped supply); see each case README.  Their objectives are not
comparable with the published stochastic results.  `gas_liu_iegs_6b7n`
is: the paper's dispatch is itself a deterministic LP, and gtopt
reproduces its published objectives
(`scripts/gasnet2gtopt/tests/test_literature_liu_iegs.py`).

The central-Chile Renca cases (`gas_cc_renca227_bstoff`,
`gas_cc_renca227_bston`), their source networks
(`central_chile*.gasnet.json`) and the Peru / Camisea study scenarios
are not in this repository: they live in the external case repository
under `chile/gas_network/central_chile_renca/` and
`peru/gas_network/camisea/`.  Point `GTOPT_CASES_DIR` at it
(`eval "$(bash tools/get_cases.sh)"`) to register their CTest entries
and run the matching `test_gtopt_integration.py` groups
(`central_chile_renca`, `multi_day_linepack`, `peru_camisea`, the slow
`peru_kp43`); without it they are skipped.

### Datasets surveyed but not used

LNG: no open source publishes a single-terminal LNG optimisation with
its full data and optimum.  The inventory-routing benchmarks (Goel et
al. 2012, MIRPLib, Andersson et al.) embed ship routing, which an
`LngTerminal` does not model; the valuation and scheduling studies
(Lai et al. 2011, Moraes & Faria 2016, Khaloie & Vallée) are
stochastic or do not print their price data.  The LNG validation
therefore uses the published Belgian network, whose Zeebrugge supply is
an LNG terminal (`gas_dewolf_belgium_lng`).

Several open gas or gas–electric datasets were reviewed and not
bundled: GasLib-24/40/134/135 (meshed or large; possible future
cases), GasPowerModels.jl GasLib-11 + 5-bus (the gas side is the same
GasLib-11), the Ordoudis et al. EL-NG data (GPL-3.0; the CC BY 4.0
Ratha variant is used instead), and datasets whose licence does not
permit redistribution (non-commercial, unstated or missing licences)
or whose model is transient or copper-plate.  The original papers of
the 6-bus/7-node system (Liu et al. 2009) and of De Wolf & Smeers are
paywalled; their data and optima are taken from the open sources cited
above (Liu et al. 2023, GAMS / MINLPLib, Bakhouya & De Wolf), as small
numeric tables with citation.  GasModels.jl `case-6` variants with
compressor power limits or an energy cost (published −167.190 and
−191.169 with elevation) need the nonlinear compressor power
`f (r^m − 1)`, which gtopt does not model; GasPowerModels.jl tests
assert no objective values.

## Sources

<a id="s1"></a>[1] C. A. Saldarriaga Cortés, *Planeamiento Integrado de
Sistemas Energéticos: Un Enfoque Estocástico Multietapa*, doctoral
thesis, Universidad Tecnológica de Pereira, 2018 (repository record
2019), <https://hdl.handle.net/11059/10887>.

<a id="s2"></a>[2] M. Schmidt et al., "GasLib — A Library of Gas Network
Instances", *Data* 2(4):40, 2017, doi:10.3390/data2040040; data
<https://gaslib.zib.de>, CC BY 3.0.  Required citation: M. E. Pfetsch et
al., "Validation of Nominations in Gas Network Optimization: Models,
Methods, and Solutions", ZIB-Report 12-41, 2012 (published in *Optim.
Methods Softw.* 30(1):15–53, 2015, doi:10.1080/10556788.2014.888426).

<a id="s3"></a>[3] D. De Wolf and Y. Smeers, "The Gas Transmission
Problem Solved by an Extension of the Simplex Algorithm", *Management
Science* 46(11):1454–1465, 2000, doi:10.1287/mnsc.46.11.1454.12087.

<a id="s4"></a>[4] GasModels.jl, Los Alamos National Laboratory, MICOT
LA-CC-13-108, BSD-3-Clause, <https://github.com/lanl-ansi/GasModels.jl>
(licence text in `cases/gas_case6/LICENSE-GasModels.md`).

<a id="s5"></a>[5] D. Hu, "Datasets for reliability unit commitment to
manage natural gas cost in power system operations", Mendeley Data, V1,
2019, doi:10.17632/ynb88g67xy.1, CC BY 4.0.  Related paper: D. Hu and
S. M. Ryan, *Int. J. Electr. Power Energy Syst.* 108:303–313, 2019,
doi:10.1016/j.ijepes.2018.12.047.

<a id="s6"></a>[6] A. Ratha, A. Schwele, J. Kazempour, P. Pinson,
S. Shariat Torbaghan and A. Virag, "Affine Policies for Flexibility
Provision by Natural Gas Networks to Power Systems", *Electric Power
Systems Research* 189:106565, 2020, doi:10.1016/j.epsr.2020.106565;
data Zenodo, doi:10.5281/zenodo.3755120, CC BY 4.0.

<a id="s7"></a>[7] C. Ordoudis, P. Pinson and J. M. Morales, "An
Integrated Market for Electricity and Natural Gas Systems with
Stochastic Power Producers", *European J. Oper. Res.* 272(2):642–654,
2019, doi:10.1016/j.ejor.2018.06.036.

<a id="s8"></a>[8] GAMS Model Library, `gastrans.gms` (SEQ=217),
<https://www.gams.com/latest/gamslib_ml/libhtml/gamslib_gastrans.html>;
MINLPLib instance `gastrans`, <https://www.minlplib.org/gastrans.html>.

<a id="s9"></a>[9] B. Bakhouya and D. De Wolf, "Solving the gas
transmission problem with consideration of the compressors", open copy
<https://orbi.uliege.be/bitstream/2268/13239/1/compressors.pdf>.

<a id="s10"></a>[10] R.-P. Liu, X. Wang, B. Zeng and R. Zgheib,
"Modeling Load Redistribution Attacks in Integrated Electricity-Gas
Systems", arXiv:2312.16712, 2023.

Further literature (compressor fuel, Weymouth physics, gas–electric
co-optimisation) is listed in
[mathematical-formulation.md §9](formulation/mathematical-formulation.md#9-references)
and in the white paper bibliography.

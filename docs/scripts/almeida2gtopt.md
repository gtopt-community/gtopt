# almeida2gtopt — Brazilian hydro test systems to a gtopt SDDP case

Options that name one element or a set of elements follow the
[converter options convention](converter-options-convention.md).
`almeida2gtopt` has global options only.

`almeida2gtopt` reads the Brazilian hydrothermal test systems of IEEE
DataPort **10.21227/8pp1-dq41** ("Hydro Plant Data", K. C. Almeida, UFSC,
CC BY 4.0) and writes a gtopt planning for the medium-term hydrothermal
dispatch problem of Cicconet & Almeida, *IJEPES* 104 (2019),
doi:10.1016/j.ijepes.2018.06.004. Each case is monthly, with 12 stages
and stochastic inflows, and is solved with SDDP.

| System | Plants | Complete hydrological years | Notes |
|--------|--------|-----------------------------|-------|
| SSE2 | 2 (Nova Ponte → Miranda) | 19 | `q_max` in m³/s; uses the inflow file `inflows_SS2.txt` |
| SSP4 | 4 (Paraná) | 19 | declares `nh=7`; row 4 mixes Passo Fundo and Capivara |
| SUL7 | 7 (Iguaçu) | 19 | |
| SSE15 | 15 | 14 (series starts Dec/2008) | Serra do Facão: negative head at vmin |
| SSE23 | 23 | 3 | two tables; no `v0` (taken as vmax) and no `qmin`; typo `7 923303e-04` |

The case `cases/bra_hydro_sse2/` (SSE2) is in the repository, and so is
`cases/bra_hydro_ssp4/` (SSP4). Their READMEs give the results, the
references and the regeneration commands.

## Usage

```bash
almeida2gtopt SYSTEM.txt -o case.json [-i inflows.txt] [--name NAME] \
  [--phases monthly|two-stage] [--method sddp|monolithic] \
  [--head-model volume|fixed] [--tailrace-flow mean|zero|qmax] \
  [--production-factor-mode iterative|taylor|fixed] \
  [--inflow-kind natural|incremental] [--negative-inflow conserve|clip|keep] \
  [--first-stage-inflow mean|scenario] [--final-volume free|initial] \
  [--start-month 5] [--thermal-segments 8] [--max-scenarios N] \
  [--qmax-unit auto|m3s|hm3h] [--scale-objective 1000] \
  [--demand-fail-cost 1000] [--spill-om-cost 0.001] \
  [--sddp-max-iterations 100] [--sddp-convergence-tol 1e-4] \
  [--output-format csv|parquet] [--legacy-profile almeida] [--summary S.json]
```

`-o`/`--output` is the planning JSON, `-i`/`--inflows` the inflow file,
`-v`/`--verbose` logs INFO messages (WARNING without it).

By default the inflow file is `inflows_<SYSTEM>.txt`, next to the system
file. For SSE2 it is `inflows_SS2.txt`.

The source files are Latin-1, and the reader accepts both Latin-1 and
UTF-8. Treat the downloaded files as untrusted: the reader only parses
numbers and names, and it never evaluates anything.

## Element mapping

| 8pp1-dq41 | gtopt |
|-----------|-------|
| plant *i* | `Junction j_<name>`, plus `Reservoir rs_<name>` when vmax > vmin (hm³; `flow_conversion_rate` 0.0036 hm³/(m³/s·h); `use_state_variable`) |
| turbined flow q ≤ q_max | `Turbine tb_<name>` from `j_<name>` to the junction of the downstream plant (`ito`), or out of the system |
| spill u | `Waterway sp_<name>` to the downstream plant; a terminal plant gets a `drain` on its junction |
| generation | `Generator g_<name>` (MW, 0 $/MWh) |
| produt · h(v, q+u) | `Turbine.production_factor` κ(v0) in MW/(m³/s). With `--head-model volume`, a one-segment `ReservoirProductionFactor` (slope produt·cv1, in MW/(m³/s) per hm³), which gtopt refreshes during SDDP |
| natural inflow | `Flow in_<name>`: the incremental inflow per (scenario, month) |
| load pd · factor | `Demand load` with a monthly `lmax` on bus `b1` |
| c0 + c1·P + c2·P² (P in p.u. of 100 MVA) | `thermal_k` generators: secant segments in $/MWh. The constant c0 is left out of the LP and reported in the summary |
| historical year | a scenario and a scene (probability 1/N), and one SDDP aperture on every phase |

* **Head.** h = cv0 + cv1·v − cq0 − cq1·(q+u) [m]. gtopt's production
  factor depends on the volume only, so the afterbay term is evaluated
  at a reference outflow (`--tailrace-flow`; the default is the mean
  natural flow at the plant). The bilinear κ(v)·q is linearised by
  gtopt according to `model_options.production_factor_mode`.
* **Energy scale.** `energy_equivalent_factor` = Σ κ along the downstream
  chain / 0.0036, in MWh/hm³. gtopt's `energy` scale mode then scales the
  volumes to about 0.4 MWh per LP unit, inside [0.1, 100].
* **Inflows.** The ONS natural flows are turned into incremental flows:
  the natural flow of the plant minus the natural flows of the plants
  directly upstream. When a difference is negative (Miranda < Nova Ponte
  in 80 of 238 months), `--negative-inflow conserve` sets it to 0 and
  rescales the positive months of the 12-month window, so the window
  volume stays max(0, Σ raw). `clip` only sets it to 0, which adds water.
  `keep` leaves it negative, as a forced withdrawal.
* **Phases.**
  * `monthly` (default): 12 phases with stagewise-independent apertures.
    The apertures overwrite every scene's inflows, so the scenes share
    one future and the case sets `sddp_options.cut_sharing_mode =
    "exchangeable"`. Without it each year refines the cost-to-go only
    along its own path (SSE2, fixed head: LB 30.9 after 52 iterations,
    105.7 with sharing). The forward pass follows the historical years,
    which are serially correlated, so its "UB" is the policy's
    historical cost, not an upper bound of the stagewise-independent
    model; use `forward_sampling_mode = "apertures"` for an in-model UB.
  * `two-stage`: month 1 here-and-now, then months 2–12 as one recourse
    phase per year; this is the paper's structure.
  * `--method monolithic` always writes one phase. gtopt's monolithic
    method solves several phases one after another, myopically, so a
    single phase is the only correct choice. The result is the
    wait-and-see value.
* **Month 1.** The month-1 inflow is the mean over the years by default,
  which makes the first stage deterministic.
* **Spill cost.** `spill_om_cost` defaults to 0.001 USD/hm³. gtopt's own
  default of 1 USD/hm³ is not small next to these thermal costs
  (0.0075–0.017 USD/MWh).

## Data quirks handled

* `q_max` is in hm³/h in SSP4, SUL7, SSE15 and SSE23, but in m³/s in
  SSE2. `--qmax-unit auto` picks the unit that matches the generation
  capacity.
* A declared `nh` that differs from the number of table rows gives a
  warning, and the rows are used.
* A digit lost to a space (`7 923303e-04`) is repaired.
* SSE23 has no `v0`, so v0 = vmax.
* Negative forebay slopes (Miranda, Promissão) and a head ≤ 0 at vmin
  (Serra do Facão) are reported. κ is clamped at 0.
* Plant names come in three styles: `(1) Name`, `Name (1)` and
  `1.Name.`.
* The SS2 header says "to April/23", but the file has 238 rows
  (May/2004–Feb/2024). Rows with an unusual column count are dropped
  with a warning, and only complete hydrological years are used.

## `--legacy-profile almeida`

The profile sets `--phases two-stage`, the two-stage stochastic problem
of the paper. Explicit flags override it. By default the converter
writes the clean monthly SDDP formulation.

## Validation

`cases/bra_hydro_sse2/reference_nlp.py` is an independent reference
(scipy/HiGHS). It has three modes:

* `--head fixed` solves the extensive-form LP of the converter's
  fixed-head model.
* The default mode runs a sequential LP with Taylor rows of
  p = produt·h(v, q+u)·q and a trust region, i.e. the true nonlinear
  model.
* `--gtopt-out DIR --case JSON` re-evaluates a gtopt solution exactly.

**Fixed head.** gtopt's two-stage SDDP gives LB = UB, equal to the
extensive-form LP on all five systems:

| System | Expected thermal cost (USD/yr) |
|--------|-------------------------------|
| SSE2 | 511.5698 |
| SSP4 | 195,511.65 |
| SUL7 | 154,289.72 |
| SSE15 | 88,308.57 |
| SSE23 | 342,407.54 |

**Head-dependent production (iterative κ).** The table compares the
policy's cost, re-evaluated exactly, with the nonlinear two-stage
optimum (USD/yr, without c0):

| System | gtopt two-stage, exact | Nonlinear reference | Difference |
|--------|------------------------|---------------------|------------|
| SSE2 | 16,180 | 14,975 | +8.0 % |
| SSP4 | 274,152 | 227,065 | +20.7 % |
| SUL7 | 188,825 | 176,021 | +7.3 % |
| SSE15 | 173,270 | 141,229 | +22.7 % |
| SSE23 | 999,232 | 627,343 | +59 % |

The gap comes from the linearisation: the LP has no term that values
keeping the head high, so the policy draws reservoirs down. Taylor mode
changes it by less than 3 %.

The LB is above the UB under iterative κ (`simulation_ub_mismatch`),
because cuts computed with an earlier κ are stale. See the
production-factor section of the mathematical formulation.

The published optima of Cicconet & Almeida (2019) could not be compared:
the paper is closed access.

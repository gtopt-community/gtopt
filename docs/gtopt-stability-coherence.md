# gtopt ↔ gtopt-stability coherence

gtopt (planning / dispatch) and gtopt-stability (RMS time-domain
simulation) must simulate the **same system**: the same lines, units,
bases, costs, parameters, topology and operating point.  This page lists
the mechanisms that guarantee it (#957, #958; integration
review §4).

## 1. One network model

| Piece | Where | Contract |
|-------|-------|----------|
| Branch data | `acpf::network_from_system` (`include/gtopt/ac_network.hpp`) | The AC check, the AC-OPF and the stability loader build their branches here.  Impedances are divided by `impedance_base` = V² / S (a line with `voltage`) or `ac_check_base_mva` / S (a p.u. line); the charging is `shunt_q` / S. |
| π stamp | `acpf::branch_blocks` (`include/gtopt/ac_power_flow.hpp`) | MATPOWER π: yff = (ys + j b/2)/τ², yft = −ys/conj(t), ytf = −ys/t, ytt = ys + j b/2.  `ZeroImpedanceMode` (the one policy enum of acpf, the AC-OPF, `network_from_system` and gtopt-stability): `floor` (power flow: \|z\| ≥ 1e-9) or `open` (AC-OPF: r = x = 0 carries nothing); `acpf::stamped_impedance` is the impedance every stamp uses. |
| Bus conductance | `acpf::Network::g_shunt` | Per-bus G [p.u.], a constant-conductance load G·\|V\|².  `network_from_system` fills it from `Bus.shunt_p` [MW at 1 p.u.] like `shunt_q` (0 when unset). |
| Unit convention | `model_options.line_impedance_units` | `ohm_kv` (every line with a reactance has `voltage` > 0; X, R in Ω), `pu` (p.u. on the system base, no `voltage`), unset (the per-line rule above, with the mixed-units warning).  Merging files that declare different conventions is an error. |

Both tools stamp with the same code, so a difference between them is a
data difference, which the validators below report.

**Zero-impedance branches** (|z| < 1e-9 p.u., e.g. a `tie` coupler,
and every line the LP treats as a zero-impedance tie):
`NetworkBase::zero_impedance` = `floor` (\|z\| floored at 1e-9), `open`
(AC-OPF default: no series admittance) or `merge` (collapse the buses
the branch joins into one bus, `SystemNetwork::bus_map`, shunts summed;
the merged branches in `SystemNetwork::merged`).  `merge` joins exactly
the LP's ties: `LineBranch::tie` is `PlanningOptionsLP::
classify_line_reactance` = `tie` (`acpf::is_lp_tie`, with the resolved
tie floor `max(dc_line_reactance_threshold, tiny_reactance_rel_threshold
× median |X/V²|)`), so there is no second threshold.

The AC check uses `merge` by default (`model_options.ac_check_tie_mode`;
`floor` restores the stamp at \|z\| ≥ 1e-9).  The power flow then
solves the LP's network, the merged planning buses report the voltage of
their AC bus, and each tie's AC flow is the bus balance of its planning
buses (`acpf::merged_tie_flows`: injection, the units' AC slack share,
minus the AC flows over the kept branches; a spanning tree per merged
group, a tie that closes a loop of ties carries 0).  Under `floor` the
LP ties of a large grid make the Newton Jacobian near-singular: with
\|z\| = 1e-9 p.u. on 1 MVA the tie admittance is 1e9 and round-off
alone (1e9 × 2e-16) exceeds the 1e-8 MVA tolerance.  The fingerprint
keeps the unmerged network; the manifest records the count
(`zero_impedance_branches`) and the AC check's mode; V1 warns when two
tools use different modes on a network that has such branches.

**DC links** are never dropped: the operating point carries each link's
LP injections at both ends (`ac_check_op_dclink`: `bus_a`, `bus_b`,
`p_a`, `p_b` [MW], loss included), and gtopt-stability models the link
as two constant-P injections (Q = 0), listed in
`GtoptCase::approximations` and warned by V2 (`V2.dc_link`) until a
dynamic HVDC model replaces it.

## 2. One input file set

A planning file may carry the gtopt-stability sections `dynamics` and
`stability` at the top level.  gtopt's strict parser accepts exactly
these keys (`k_foreign_planning_sections`,
`include/gtopt/json/json_foreign_sections.hpp`), logs one warning per
section, and ignores them; a misspelt or nested key still fails.
`GTOPT_JSON_FOREIGN_SECTIONS=off` restores the strict behaviour.  The
Python contract checker (`gtopt_shared.json_contracts`) reads the same
list from the header.

## 3. Network fingerprint

`acpf::network_fingerprint` hashes the canonical network rows
(`"gtopt-network-v1"`, then one line per bus and branch, sorted by uid)
with SHA-256.  Rows are in **physical units**: r, x in Ω/kV² (= p.u. on
1 MVA), b in MVAr, tap, shift in degrees, bus kV; so a p.u. and an Ω/kV
planning of the same grid have the same hash, and file order does not
matter.  The run manifest (`gtopt_manifest.json`, `integrity_options.
manifest`) records `network_fingerprints` per stage;
`gtopt_check_fingerprint network show|compare` reads them.

## 4. Operating-point hand-off

`model_options.ac_check_emit_operating_points = true` makes the AC check
write the point of every checked block (`output_format`, keyed by
scenario / stage / block / planning uid):

| Table | Columns |
|-------|---------|
| `ac_check_op_meta_s<scene>_p<phase>` | `converged`, `f_base` [Hz] (`model_options.f_base`; NaN: unset), `network` (`sha256:<hex>` of the stage) |
| `ac_check_op_bus_*` | `uid`, `slack`, `vm` [p.u.], `va` [rad], `b_shunt` [MVAr at 1 p.u., incl. switched banks] |
| `ac_check_op_generator_*` | `uid`, `status` (commitment u when present), `p` [MW incl. its AC slack share], `q` [MVAr], `vset` [p.u.] |
| `ac_check_op_demand_*` | `uid`, `p` [MW served], `q` [MVAr] |
| `ac_check_op_line_*` | `uid`, `in_service`, `tap`, `shift_deg`, `p_lp` [MW, the LP flow a → b], `p_ac`, `q_ac` [MW / MVAr at the a end; a merged tie: `p_ac` from the bus balance, `q_ac` NaN] |
| `ac_check_op_capacitor_*` | `uid`, `steps`, `q` [MVAr] |
| `ac_check_op_dclink_*` | `uid`, `bus_a`, `bus_b`, `p_a`, `p_b` [MW injected at each end] |

The reactive generation of a PV / slack bus is split among its
voltage-holding units at the **same fraction of their Q range** (q_u =
lo_u + f·(hi_u − lo_u)), so every unit is inside its limits when the bus
is.  gtopt-stability's loader (`gtopt_stability/gtopt_case.hpp`) reads
these tables, refuses a point whose fingerprint differs from the
planning's, builds its `NetworkCase` from `network_from_system`, and
applies the same Q rule (`split_machine_q`).

## 5. Validators

| Id | Checks | Where |
|----|--------|-------|
| V1 | the same (r, x, b, tap, shift, kV) in physical units, relative 1e-9; declared repairs warn | `coherence_v1_network` |
| V2 | the same buses, lines, islands; the slack of each island = gtopt's reference bus | `coherence_v2_topology` |
| V3 | mbase = `rated_power`, H = `inertia_constant` (each effective: the `InertiaProvision` field, else inherited from the `Generator` — the message names the origin); units in service have a model (or are declared unmodeled); a unit off in gtopt is off | `coherence_v3_machines` |
| V4 | unit and demand P within 1e-6 MW; AC − DC losses above a reported threshold warn; the demand ZIP compositions (`Demand.zip`) equal coefficient by coefficient | `coherence_v4_operating_point` |
| V5 | `vset`, `qmin`, `qmax` | `coherence_v5_qv` |
| M1–M3, A1–A3 | the full ↔ reduced network map of `gtopt-net reduce` | `gtopt_reduce_network/_network_map.py`, `--verify-map` |

V1–V5 are one "coherence" registry on the shared validation framework
(`include/gtopt/validation/coherence.hpp`), so gtopt-stability runs the
same rules on its loader output.

## 6. Round-trip tests

| Test | Where |
|------|-------|
| T1 the emitted point re-solves to itself (gtopt side; stability side through the loader) | `test_ac_operating_point.cpp`; gtopt-stability `test_gtopt_case.cpp` |
| T2 Ω ↔ p.u. impedance bases | `test_ac_network.cpp` |
| T3 the shared π stamp is bit-identical to the former AC check and AC-OPF stamps | `test_ac_network.cpp` |
| T5 file order does not change the fingerprint | `test_ac_network.cpp` |

## 7. Findings on the CEN network (pf2gtopt export of `CEN_dgs_v2`)

The CEN PowerFactory base case (3952 buses, 4311 branches, 304 lines
below the tie floor 2.65e-6) is the first full-size run of the coherence
chain.

- **PowerFactory's own dispatch** (`pf2gtopt --dispatch fixed`): with
  the LP ties merged the AC power flow converges (it diverged with them
  floored at Chimborazo / T511).  The X = 0 ties carry the LP flow
  within 0.2 MW (e.g. TR BESS GEN SOLAR hv 40.800 MW LP and AC, PFV
  LALACKAMA COLECTOR 46.600 MW LP, 46.422 MW AC).
- **gtopt's free dispatch is AC-infeasible, physically**: the DC OPF
  moves 9.6 GW away from PowerFactory's dispatch, puts 74 lines at their
  thermal limit and leaves 16 of the 62 voltage-holding units off
  (−3.9 GVAr of reactive range gone).  No power-flow setting makes that
  point solvable; it is not a solver defect.  This is the motivation for
  the stability / AC oracle: a DC plan has to be checked by an AC model
  of the same network (the hand-off of sections 3 and 4), and the AC
  findings have to flow back into the plan (`ac_check` derate / voltage
  rows, the AC-OPF), rather than be assumed away.
- **High voltages at PowerFactory's dispatch** (331 of 3651 buses above
  1.1 p.u. with the PQ units at Q = 0, median 1.044 p.u.): export gaps.
  The 265 units that hold no voltage now keep their load-flow Q
  (`pf2gtopt` `pq_fixed_q`, net +194 MVAr, Σ\|q0\| 948 MVAr): 70 buses
  above 1.1 p.u., median 1.024 p.u.  The rest sit mostly in 66 kV
  radial areas (Alcones, Portezuelo, Marchigüe 66 kV at 1.24 p.u.),
  where PowerFactory's on-load tap changers and switched banks hold the
  voltage; the export keeps the taps at their position.  Remote voltage
  regulation cannot be
  exported from this DGS: it carries no controlled-bus pointer (no
  ElmSym/ElmGenstat `p_cbus`, no ElmStactrl), and no load-flow results
  (ElmTerm has only `vtarget`), so PowerFactory's own voltage profile is
  not available to compare with; an export with the station controllers
  and the `m:u` results of the study case is needed for that.


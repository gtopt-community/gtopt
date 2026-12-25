# Leaf elimination for radial LinDistFlow networks

`gtopt-net leaf-eliminate` (`scripts/gtopt_reduce_network/_leaf_elimination.py`)
removes the leaves of a radial LinDistFlow network
(`model_options.network_model = "lindistflow"`) without changing the
optimum.  It runs alone: no clustering, no `--target-buses`, no
`--bus-ratio`.  The kept constraints are user constraints over
`bus.vsq`, `generator.generation`, `demand.load` and `generator.qgen`
(PAMPL variables since the PAMPL bus voltage work).
`gtopt-net recover-leaves` rebuilds the leaf voltages and flows from the
reduced solution and writes the loss certificate.

## 1. Why it is exact

A leaf bus $`\ell`$ is joined to its junction $`j`$ by one branch $`L`$.  Its
active and reactive balances leave the branch only one choice: it
carries the leaf's net withdrawal

```math
P_\ell = \sum_{d \in \ell} p_d - \sum_{g \in \ell} p_g, \qquad
Q_\ell = \sum_{d \in \ell} \rho_d\, p_d - \sum_{g \in \ell} q_g ,
```

with $`\rho = \operatorname{sign}(pf)\tan(\arccos|pf|)`$ (`reactive_ratio`)
and $`q_g`$ the `qgen` column of a unit with `qmin`/`qmax`, else
$`\rho_g p_g`$.  The LinDistFlow drop row of the branch
(`source/line_lindistflow.cpp`) gives the leaf voltage

```math
w_\ell = w_j - k_r P_\ell - k_x Q_\ell, \qquad
k_r = \frac{2r}{V^2},\; k_x = \frac{2x}{V^2}
```

(r, x in Ω, V the line voltage in kV, w in p.u.²), whichever end of the
branch is the leaf, because $`P_{ab}`$ changes sign with the orientation.
Moving the leaf's demands and generators to $`j`$ keeps the junction's
balances exact.  The rows the leaf and its branch imposed stay:

| Row | Form |
|-----|------|
| `vmin` | $`w_j - k_r P_\ell - k_x Q_\ell \ge (v^{\min}_\ell + \mu)^2`$ |
| `vmax` | $`w_j - k_r P_\ell - k_x Q_\ell \le (v^{\max}_\ell - \mu^+)^2`$ |
| `flow_ab`, `flow_ba` | $`-t^{ba} \le P_{ab} \le t^{ab}`$ |
| `mva_k` | $`\cos\theta_k P_{ab} + \sin\theta_k Q_{ab} \le c S`$, $`\theta_k = 2\pi k/n`$ |

$`\mu, \mu^+`$ are `ldf_vmin_margin` / `ldf_vmax_margin`, $`n`$ =
`mva_polygon_sides`, $`c = \cos(\pi/n)`$ under `mva_polygon_inscribed`,
else 1, and $`S`$ the larger directional rating, as gtopt builds them.
With the rows kept, every feasible point of the reduced LP maps to a
feasible point of the full LP with the same cost and back, so the
optimum and the junction voltages are unchanged.

## 2. Certified slackness

Most rows can never bind.  Each row is bounded by interval arithmetic
over the injection bounds of the elements it contains, per block:

- generator $`p_g \in [\min(0, p^{\min}), \min(p^{\max}, C\cdot\text{profile})]`$
  (the maximum profile over scenarios);
- demand $`p_d \in [0, l^{\max}]`$ (curtailment allowed);
- `qgen` $`\in [q^{\min}, q^{\max}]`$ (unset = unbounded: the row is kept);
- $`w_j`$ in the junction's own band (a reference bus: fixed).

A row whose upper bound is below its limit in every block (relative
tolerance $`10^{-9}`$) is dropped; the others are kept.  A kept row whose
limit varies per block, or with more than `--max-row-terms` variables,
keeps the leaf instead.

## 3. Subtree collapse

After a round, a junction left with one branch is a leaf.  Its branch
carries the whole subtree's withdrawal (the moved elements are now its
own), so the same rows apply.  Rows already anchored at its $`w`$ are
rewritten through $`w_j = w_k - k_r P_j - k_x Q_j`$ and certified again:
the voltage drop accumulates along the path, and rows anchored at a
reference bus (fixed $`w`$) usually certify.  The pass stops when no leaf
is left, at `--max-rounds`, or when a row grows past `--max-row-terms`.

## 4. Untouchable buses

Never eliminated: reference buses, the DC zone of the mixed model
(`ldf_voltage_max`, `Bus.network_model`), buses adjacent to the DC zone
(boundary / head), buses at or above `--hv-kv`, buses with a role `type`
(`boundary`, `head`, `yard`, `sen_eq`, `sen`, `slack`), `--protect-bus`,
buses hosting anything but demands and generators (capacitors,
batteries, ...), buses referenced by a user constraint, and elements or
lines with fields the pass does not model (taps, `shunt_q`, `vset`,
`smax`, schedules from files, ...).  The reason of each is in the
mapping file.  A case with `ldf_radiality`, `ldf_q_loss_segments > 0`,
per-unit impedances or `user_constraint_file`s is refused.

## 5. Losses: `--leaf-loss-policy` (required)

The active-power loss modes of `use_line_losses` still apply under
LinDistFlow, so removing a lossy branch is not exact by itself.

| Policy | Effect |
|--------|--------|
| `keep_lossy` | eliminate only branches whose loss model resolves to none: exact |
| `booked_expected` | book the branch loss as a forced demand at the junction per block, evaluated with the line's own loss model (mode, `loss_segments`, rating envelope, `_leaf_losses.py`) at the leaf's expected net flow ($`l^{\max}`$ minus the probability-weighted profile output, no curtailment); the certificate measures the error |
| `drop` | no losses on the eliminated branches: a model change, flagged in the mapping (`model_change: true`) |

gtopt books a line's loss at the receiving bus and its flow column is the
sending-end flow $`f`$.  A branch feeding a withdrawing leaf (net
withdrawal $`w \ge 0`$) therefore carries $`f`$ with
$`f - \ell(f) = w`$, and the booked loss is $`\ell(f)`$, not
$`\ell(w)`$; an injecting leaf is the sending end and books
$`\ell(|w|)`$ (`LossModel.sending_flow` / `branch_loss`).  Lines with a
`sender` or `split` `loss_allocation_mode` have no mirror and keep their
leaf.  The reduced objective also lacks the `loss_thermal_cost` tie-break
cost of the eliminated loss columns ($`\varepsilon`$ per MWh of booked
loss): with the default $`\varepsilon = 0.1`$ USD/MWh it is below the
objective by that amount even when the certificate is zero.

`booked_expected` needs an expected flow: a dispatchable generator (no
profile) in the subtree keeps the leaf.  Loss models without a Python
mirror (`tangent_signed_flow`, `tangent` / `midpoint` layouts, a
decoupled `loss_envelope`, unrated lossy lines) keep the leaf under
`keep_lossy` and `booked_expected`.

## 6. Recovery and certificate

`recover-leaves` reads the reduced run (`Generator/generation_sol`,
`Demand/load_sol`, `Generator/qgen_sol`, `Bus/vsq_sol`) and writes:

- `leaf_line.parquet`: per eliminated branch and block, $`P_{ab}`$ [MW],
  $`Q_{ab}`$ [MVAr], the booked loss and the true loss [MW];
- `leaf_bus.parquet`: $`w_\ell`$ [p.u.²] and $`|V_\ell|`$ [p.u.], top-down
  from the surviving junctions;
- `leaf_certificate.json`: the largest $`|{\rm booked} - {\rm true}|`$
  [MW], its duration-weighted total [MWh] and that total as a percentage
  of the true losses of the eliminated branches.

$`P_{ab}`$ is the sending-end flow of the branch (as gtopt's
`Line/flow_sol`), also in the voltage drop $`w_\ell = w_j - k_r P - k_x Q`$.
The true loss of a branch is its loss model at the recovered flow, with
the descendants' true losses replacing their booked ones (bottom-up).
Under `keep_lossy` the certificate is zero by construction.

The equivalence tests (`tests/test_leaf_equivalence.py`, need
`GTOPT_BIN`) solve a 6-bus radial feeder full and reduced with HiGHS:
lossless with a binding leaf rating and a binding leaf voltage floor
(same objective, same junction voltages, recovered leaf voltages and
flows equal to the full solve), and lossy under `booked_expected`
(objective difference within the certificate bound).

## 7. Usage

```bash
gtopt-net leaf-eliminate case.json -o case.leaves.json \
  --leaf-loss-policy booked_expected
gtopt case.leaves.json --solver highs --set output_directory=out_leaves
gtopt-net recover-leaves out_leaves --mapping case.leaves.leafmap.json \
  -o out_leaves/leaf_recovery
```

`--dry-run` prints the counts without writing the case.  The reduced
case can be fed to `gtopt-net reduce`, but the clustering is not exact
and must not merge a bus that a leaf user constraint references.

On the Santiago T+D case (59,834 buses, 60,184 lines, 16 blocks,
`use_line_losses = true` with 8 segments), the dry run gives:

| Policy | Buses eliminated | Rounds | User constraints | Main skip reasons |
|--------|------------------|--------|------------------|-------------------|
| `keep_lossy` | 0 | – | 0 | every branch lossy (28,337 first-round leaves) |
| `booked_expected` | 43,043 | 16 | 58,794 | 951 rows over 32 terms, 8 dispatchable units, 6 taps |
| `drop` | 46,689 | 25 | 65,788 | 596 rows over 32 terms, 19 taps |

Under `booked_expected` the case goes from 59,834 to 16,791 buses and
from 60,184 to 17,141 lines, plus 43,043 forced loss demands and 58,794
user constraints (one row per block each: 0.94 million rows over few
variables).  Of the eliminated leaves' rows, 91 `vmin` and 27,684
`vmax` rows certify slack (equal bands at leaf and junction leave the
`vmin` row of every loaded leaf uncertifiable), and all but 484 flow
and polygon rows certify.  The pass takes about 45 s.

# Exact network reduction (DC / transport)

`gtopt-net exact-reduce` (`scripts/gtopt_reduce_network/_exact_reduce.py`)
removes buses and lines of a DC (Kirchhoff) or transport case **without
changing the optimum**: the reduced LP has the same objective, the same
dispatch and the same nodal prices at every kept bus.  It is the exact
counterpart of `gtopt-net reduce` (k-bus clustering, an approximation)
and of `gtopt-net leaf-eliminate` (exact, LinDistFlow only).  It runs
alone: no clustering, no target bus count.  `gtopt-net exact-recover`
rebuilds the flow of every original line from a solved reduced run.

Nothing changes by default: the reduction is a separate subcommand, and
each rule can be switched off (`--no-parallel`, `--no-series`,
`--no-dead-ends`, `--no-antennas`).

## 1. Rules and why each is exact

The four rules run to a fixed point (a series merge can create a
parallel pair, an antenna collapse can leave a bare degree-2 bus).

### 1.1 Parallel circuits (`parallel-merge`)

All mergeable lines between the same two buses become one line.

Under Kirchhoff the members share the angle difference
$`\theta_a - \theta_b`$, so member $`i`$ carries the share

```math
s_i = \frac{1/x_i}{\sum_j 1/x_j}, \qquad f_i = s_i\,F,
\qquad x_{eq} = \frac{1}{\sum_j 1/x_j}
```

of the corridor flow $`F`$ (with $`x = X/V^2`$, the KVL coefficient).
Every member limit $`|f_i| \le \bar f_i`$ is then
$`|F| \le \bar f_i / s_i`$, and the exact corridor limit is the first one
to saturate, per direction:

```math
\bar F_{ab} = \min_i \frac{\bar f_{i,ab}}{s_i}.
```

Under transport (no KVL) the members are independent flow variables
that only enter the two bus balances through their sum, so the exact
corridor limit is $`\sum_i \bar f_i`$.

When the same case is solved both ways (a cascade with a transport level
and a Kirchhoff level shares one network), a group is merged only when
the two limits coincide ($`\bar f_i \propto 1/x_i`$, e.g. identical
circuits); otherwise it stays (`parallel-kept-mixed`).

### 1.2 Series chains (`series-merge`)

A bare bus with exactly two lines passes the same flow through both
(its balance has no other term), so

```math
x = x_1 + x_2, \qquad \bar F_{ab} = \min(\bar f_{1,ab}, \bar f_{2,ab})
```

per direction, with each member's direction taken along the chain.  The
angle of the removed bus is $`\theta_a - x_1 F`$; nothing else reads it.
A chain is never merged through a transformer nor across two known
voltage levels (more than 5 % apart), nor between a line with a `voltage`
(Ω/kV) and one without (p.u.): their $`X/V^2`$ have no common base.

### 1.3 Dead ends (`dead-end`)

A bare bus with one line forces that line's flow to 0: the bus and the
line go.

### 1.4 Antennas (`antenna`)

A bus with one line whose only components are generators and demands is
collapsed into the other end (its components move there) **only when
the line can never bind**:

```math
\sum_{g} \overline{p}_g \le \bar f_{\ell \to p}, \qquad
\sum_{d} \overline{l}_d + \sum_g \max(0, -\underline{p}_g)
\le \bar f_{p \to \ell},
```

with $`\overline{p}_g`$ the largest `pmax` (scalar or inline schedule; a
unit without `pmax` uses its `capacity`), $`\underline{p}_g`$ the smallest
`pmin` and $`\overline{l}_d`$ the largest `lmax`.  Then the line limit is
redundant, the line is radial (no KVL loop) and its flow is the leaf's
net injection, so removing it and moving the components leaves the
feasible set of every other variable unchanged.  A component with a
file-backed bound or an expansion (`expcap`, `expmod`, `capmax`,
`annual_capcost`), or any other element on the leaf (battery, converter,
...), keeps the antenna.

An antenna that may bind stays in the case: a bound on the aggregated
injection would be exact, but it needs a user constraint per leaf, which
the LP does not save.  gtopt's own
`model_options.line_direction_mode = "structural"` then fixes the flow
direction of such radial lines and drops dead-end lines inside the solver.

## 2. What never merges

A line kept by these rules keeps its uid, name and every field.  It
still counts in the degree of its buses, so a bus it touches is never
eliminated through it.

| Kept line | Why |
|-----------|-----|
| referenced by a user constraint (`line("...")` inline or in `uc_*.pampl`), a line commitment, a contingency (`lines`, `monitored`), any other element, or `--protect-line` | its constraint must still resolve |
| any field beyond `uid`, `name`, `type`, `description`, `bus_a`, `bus_b`, scalar `reactance` / `voltage` / `resistance` / `lossfactor` / `tmax_ab` / `tmax_ba`, a neutral `tap_ratio` (1) / `phase_shift_deg` (0) and an always-on `active` | expansion (`expcap`, `expmod`, `capacity`), costs (`tcost`), schedules, ratings, DLR, ... have no single-line equivalent |
| `resistance` or `lossfactor` > 0 while line losses are on in some solve | a lossy chain has no exact equivalent under the PWL loss models (the loss of a merged line is not the sum of its members' PWL losses), so lossy lines are always kept; with `use_line_losses = false` (or `line_losses_mode = "none"`) in every solve they merge |
| under Kirchhoff: no `reactance` or `type: "dc"` | a DC link: no KVL row, its flow is free |
| under Kirchhoff: a zero-impedance tie | see Section 3 |
| under Kirchhoff: an end bus with `use_kirchhoff = false` or a `voltage` at or below `kirchhoff_threshold` | that line has no KVL row |

A bus is never eliminated (series, dead end, antenna) when it is
referenced by anything but the `bus` of a generator or demand (a battery,
a converter, a reserve zone, a `bus("...")` in a user constraint,
`--protect-bus`), or when it has a field beyond `uid`, `name`, `type`,
`description`, `voltage`, `lat`, `lon` and an always-on `active`
(`reference_theta`, `use_kirchhoff`, LinDistFlow data, ...).  LinDistFlow
cases are refused (`leaf-eliminate` covers them).

The network settings are read from the case's `model_options` and from
every cascade level's `model_options`: a rule applies only when it is
exact for every solve of the case (single-bus levels ignore lines).

## 3. Zero-impedance ties

gtopt turns a line with `X = 0` or `|X/V²|` below a floor into a
zero-impedance tie (`model_options.tiny_reactance_mode = "tie"`).  The
floor is `max(dc_line_reactance_threshold, tiny_reactance_rel_threshold ×
median |X/V²|)`, the median per line voltage level by default — a
statistic a reduction moves.  So the reduction mirrors the full case's
floor (`planning_lp.cpp`), keeps every tie unmerged, writes each tie with
`reactance = 0` (a declared tie, the same LP rows) and sets
`model_options.tiny_reactance_rel_threshold = 0` in the reduced case.
Exactly the same lines are then ties in both cases; a parallel merge
whose $`x_{eq}`$ would fall below the absolute floor is not done.  A line
with a scheduled reactance or voltage near the floor makes the reduction
stop with an error (set `tiny_reactance_rel_threshold = 0` in the input).

## 4. Outputs and recovery

`gtopt-net exact-reduce case.json -o case.exact.json` writes

| File | Content |
|------|---------|
| `case.exact.json` | the reduced case (merged lines `exact_<uid>`, uids above the original maximum + 1 000 000) |
| `.busmap.csv` | every original bus → its representative (itself, or the bus it was merged into) |
| `.linemap.csv` | every original line → its equivalent (empty for dead ends and antennas) and the rule path (`kept`, `parallel-merge`, `series-merge`, `parallel-merge+series-merge`, `dead-end`, `antenna`) |
| `.aggregator.csv` | every generator / demand → its bus before and after |
| `.reducer_config.json` | the rules and protections used |
| `.exactmap.json` | per original line: equivalent, orientation sign and share for each flow direction; per antenna leaf, the components of the subtree it fed |

and prints a summary on stderr: buses and lines before → after, the
count per rule, the kept lines per reason.

`gtopt-net exact-recover out_reduced --mapping case.exact.exactmap.json
-o out_rec` writes `out_rec/Line/flow_sol.parquet` keyed by the original
line uids: a merged member gets $`\text{sign} \cdot s \cdot F`$ of its
equivalent (Kirchhoff: the susceptance share, the unique split;
transport: the capacity share, one optimal split among the equivalent
ones), an antenna line the net injection (generation − load) of its
subtree, a dead-end line 0.

## 5. Validation

`scripts/gtopt_reduce_network/tests/test_exact_reduce_gtopt.py` solves the
full and the reduced case with HiGHS and asserts the same objective
(relative 1e-9), the same LMP at every kept bus and the same flow on
every original line (`exact-recover`):

| Case | Buses | Lines | Rules |
|------|-------|-------|-------|
| `ieee_9b` | 9 → 4 | 9 → 4 | 2 series, 3 antennas |
| `ieee_24b_rts` (cascade: transport + Kirchhoff levels) | 24 → 23 | 38 → 33 | 4 parallel, 1 antenna |
| `ieee_57b` | 57 → 49 | 80 → 70 | 2 parallel, 7 series, 1 antenna |
| `ieee_118b` (cascade) | 118 → 109 | 186 → 170 | 7 parallel, 9 antennas |
| `ieee_14b` + parallel pair, split line, dead end, antenna (Kirchhoff and transport) | 17 → 14 | 24 → 20 | one of each |

`ieee_14b` itself does not reduce: its only candidate, the antenna of bus
8 (unit `g8`, 80 MW) on line `l7_8` (50 MW), may bind.

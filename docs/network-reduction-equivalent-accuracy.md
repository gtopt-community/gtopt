# Network reduction: how accurate is the corridor equivalent?

> **Status**: design note (#1017).  Nothing here is implemented.
> **Scope**: `scripts/gtopt_reduce_network` Pass C (`aggregate_lines`,
> [network_reduction_proposal.md](network_reduction_proposal.md) §4 Pass C
> and §5.2) and how a reduced dispatch maps back to the full network.
> **Evidence**: gtopt-stability `cases/ieee39_reduced_projection`
> (`slack_decomposition.py`, `ptdf_fit_probe.py` and their CSVs; branch
> `fix/projection-slack-distribution`).

## 1. The question

gtopt-stability projects a reduced-network dispatch onto the full network
(`project_and_solve`) and reports, per reduced corridor, the reduced flow
against the sum of its members' full flows.  On IEEE 39 reduced to 18
buses (9 HV groups plus the 9 generator buses, `aggregate_lines`
equivalents), the worst corridor error at the `base` point went from
77.6 MW (corridor 103) to 130.8 MW (corridor 108) when the source case
moved its slack from G 01 (Bus 39) to G 02 (Bus 31).  Does the accuracy
depend on the slack?

## 2. Two error sources

Per corridor, with `R` the reduced AC flow, `F_single` the projected full
AC flow with the whole reduced-vs-full mismatch on the one full slack and
`F_dist` the same with the mismatch spread over every unit pro rata of
its scheduled P:

- (i) **reduction**: `F_dist − R` — the equivalent against the full
  network at the same dispatch;
- (ii) **allocation**: `F_single − F_dist` — the loss mismatch
  (46.3 MW full vs 29.5 MW reduced) put on one slack;
- total = (i) + (ii), what the projection report shows.

Three placements: `s39` (slack Bus 39, G 02 at its 0 MW placeholder, so
G 01 closes 1527 MW — the case before the slack move), `s31` (slack
Bus 31, G 01 at 1000 MW, G 02 closes 523 MW — the case now) and
`s39_same` (slack Bus 39 with the `s31` dispatch: only the slack moves).

Maximum corridor error [MW] (corridor):

| Placement | Point | (i) reduction | (ii) allocation | total | DC reduction |
|---|---|---|---|---|---|
| s39 | base | 75.36 (103) | 6.66 (106) | 77.57 (103) | 66.45 (103) |
| s39 | load105 | 79.12 (103) | 7.44 (106) | 81.59 (103) | 69.78 (103) |
| s39 | g10_off | 94.43 (108) | 6.28 (106) | 92.68 (108) | 92.49 (108) |
| s31 | base | 132.11 (108) | 15.37 (109) | 130.81 (108) | 124.54 (108) |
| s31 | load105 | 139.06 (108) | 17.10 (109) | 137.62 (108) | 130.76 (108) |
| s31 | g10_off | 195.66 (108) | 15.86 (109) | 194.23 (108) | 188.92 (108) |
| s39_same | base | 132.11 (108) | 7.26 (106) | 130.32 (108) | 128.44 (108) |
| s39_same | load105 | 138.83 (108) | 8.08 (106) | 136.85 (108) | 134.87 (108) |
| s39_same | g10_off | 162.13 (108) | 6.53 (106) | 160.40 (108) | 159.67 (108) |

Per corridor, `base` [MW]:

| Corridor | s39 (i) | s39 (ii) | s39 total | s31 (i) | s31 (ii) | s31 total | s39_same (ii) | s39_same total |
|---|---|---|---|---|---|---|---|---|
| 101 (2–6) | −54.77 | −0.94 | −55.71 | −77.25 | −5.21 | −82.47 | −0.59 | −77.85 |
| 102 (2–16) | −52.65 | +3.30 | −49.35 | −6.03 | +2.57 | −3.47 | +3.40 | −2.64 |
| 103 (2–26) | +75.36 | +2.21 | +77.57 | +52.92 | +0.98 | +53.90 | +2.36 | +55.27 |
| 106 (2–39) | +27.79 | −6.66 | +21.13 | +26.65 | −0.43 | +26.22 | −7.26 | +19.40 |
| 107 (6–10) | +39.48 | +3.08 | +42.55 | +83.02 | +5.60 | +88.62 | +2.91 | +85.94 |
| 108 (6–14) | −64.09 | +1.72 | −62.37 | −132.11 | +1.30 | −130.81 | +1.79 | −130.32 |
| 109 (6–31) | 0.00 | 0.00 | 0.00 | −1.42 | −15.37 | −16.79 | +1.42 | 0.00 |
| 110 (6–39) | −30.55 | −5.71 | −36.27 | −29.02 | +3.22 | −25.79 | −6.68 | −35.70 |
| 111 (10–14) | +40.52 | +1.31 | +41.83 | +84.40 | +3.81 | +88.21 | +1.11 | +85.51 |
| 113 (14–16) | −24.01 | +3.03 | −20.97 | −48.49 | +5.09 | −43.40 | +2.90 | −45.59 |
| 116 (16–26) | −72.03 | +0.03 | −72.00 | −50.13 | +1.27 | −48.86 | −0.10 | −50.23 |
| radial (104, 105, 112, 114, 115, 117–121) | −0.7 to −3.2 | +0.7 to +3.3 | ≤ 0.4 | −0.7 to −3.2 | +0.7 to +3.3 | ≤ 0.4 | +0.7 to +3.3 | ≤ 0.4 |

**Reading.**

- (i) dominates (132 MW against ≤ 17 MW).  The 77.6 → 130.8 MW jump is
  not the slack: the slack move also changed the operating point (about
  523 MW went from G 01 at Bus 39 to G 02 at Bus 31, because G 02 had a
  0 MW placeholder).  With the same dispatch the slack at Bus 39 gives
  130.3 MW and at Bus 31 130.8 MW.
- (ii) is the only part that depends on the slack at a fixed dispatch.
  It is fixed on the projection side: gtopt-stability
  `ProjectionOptions::slack_distribution` (`single` default, `pro_rata`,
  `participation`); with `pro_rata` both placements give identical full
  flows (0 MW difference per corridor), with `single` they differ by up
  to 16.8 MW (corridor 109, the link of Bus 31).
- (i) is a property of the equivalent and of the operating point, not
  of the slack.  It is the subject of the rest of this note.

## 3. Why the equivalent depends on the operating point

In lossless DC the reduction error is exactly

```text
e(p) = (C · PTDF_full − PTDF_red · A) · p
```

with `p` the full injections, `A` the group aggregation (Σ of the
injections of each group at its representative), `C` the corridor
membership (signed sum of member flows) and `PTDF_red` the reduced
network's PTDF.  Consequences:

1. **No slack.**  A balanced lossless `p` has no slack; the error is
   linear in `p`.  The slack only enters through the loss mismatch, which
   is (ii).
2. **Loop space.**  Both networks satisfy KCL per group: the corridor
   flows leaving a group sum to the group's net injection in the full
   network too (the dropped intra-group branches cancel).  So `e(p)` lies
   in the loop space of the reduced graph: on IEEE 39 → 18, 10 meshed
   corridors among 7 groups, 4 independent loops.  Radial corridors
   (unit connections, the 16–19 / 16–22 cut) have zero DC error.
3. **Operating-point dependence.**  `C · PTDF_full` sees where inside a
   group the injection sits; `PTDF_red · A` does not.  A series-parallel
   corridor reactance ignores the intra-group impedances (25 dropped
   branches here), so the loop flows are wrong, by an amount that changes
   with the injection pattern.  Moving 523 MW from group 39 to Bus 31
   doubles the worst DC error (66.5 → 124.5 MW).

## 4. What a better fixed equivalent can do (measured)

`ptdf_fit_probe.py` fits the 21 corridor reactances (log-parametrised
least squares on the DC corridor flows, weak pull to the aggregate
values) and evaluates every equivalent at the six projected points.
Maximum DC corridor error [MW] (corridor):

| Equivalent | s39 base | s39 load105 | s39 g10_off | s31 base | s31 load105 | s31 g10_off |
|---|---|---|---|---|---|---|
| aggregate (shipped) | 66.45 (116) | 69.78 (116) | 92.49 (108) | 124.54 (108) | 130.76 (108) | 188.92 (108) |
| fit to s39 base | 18.47 (116) | 19.40 (116) | 55.31 (108) | 78.86 (108) | 82.81 (108) | 169.87 (108) |
| fit to s31 base | 108.71 (108) | 114.14 (108) | 63.40 (108) | 0.006 (116) | 0.006 (116) | 102.27 (108) |
| fit to all six | 27.33 (108) | 28.70 (108) | 17.04 (102) | 14.98 (108) | 15.73 (108) | 51.77 (108) |
| aggregate + loop shifts at s31 base | 63.27 (108) | 60.21 (108) | 32.04 (108) | 0.000 (111) | 6.23 (108) | 64.38 (108) |
| fit to all + loop shifts at s31 base | 42.31 (108) | 43.67 (108) | 27.68 (108) | 0.000 (119) | 0.75 (108) | 36.80 (108) |

"Loop shifts" are DC phase shifts on the corridors (minimum norm) that
cancel the error at the calibration point; by §3.2 they always can.

- A fit to one point is exact (or nearly) there and wrong elsewhere
  (fit to s31 base: 0.006 MW there, 108.7 MW at s39 base).
- One equivalent fitted to all six points halves the worst error of the
  aggregate but still leaves 15–52 MW.  The proposal's matrix PTDF fit
  (`min ‖PTDF_full − A · PTDF_reduced‖²`, §4 Pass C — documented, not
  implemented: `aggregate_lines` has only the series-parallel rule) is
  this kind of fixed equivalent, fitted to all injection directions
  instead of the likely ones; it can not do better than "fit to all" on
  the points it was not weighted for.
- No fixed equivalent with group aggregation is exact for every
  injection pattern: the intra-group position of injections is
  invisible to it (§3.3).

## 5. Proposed fix

**Per-operating-point equivalents, recalibrated in the loop that already
exists.**  The reduced model is used inside a cascade / SDDP whose
dispatch moves; the full network is available.  Calibrate the
equivalent on the dispatch it is producing:

1. **Fixed part: PTDF-matched reactances** (new `aggregate_lines` mode,
   e.g. `--equivalent ptdf_fit`, default `series_parallel` unchanged).
   Fit corridor reactances to the full network's corridor PTDFs, weighted
   by a set of representative injection patterns (historical / previous
   cascade level dispatches, the base case), not uniformly.  Cuts the
   aggregate's worst error by ~2–4× on the IEEE 39 points.
2. **Per-point part: loop-flow shifts** (new, per block or per stage).
   After a reduced dispatch, project it, compute the full DC corridor
   flows, and set one phase-shift offset per independent loop (or the
   minimum-norm offsets on the meshed corridors) so the reduced flows
   match.  Linear, one sparse solve per point, exact at the calibration
   point (§4), first-order accurate nearby.  In gtopt these are the
   fixed `Line.phase_shift_deg` angles (a stage / block schedule, not the
   controllable PST), so the LP structure does not change.
3. **Iterate** (cascade level k → k+1, or SDDP iteration i → i+1):
   reduced dispatch → projection → recalibrated shifts → reduced
   dispatch.  Stop when the corridor flows change by less than a
   tolerance; report the remaining error with the projection report.
4. **REI / Ward alternative.**  Where the injections inside a group
   change a lot between blocks (renewables, large loads at
   non-representative buses), an REI equivalent per operating point
   (ghost buses carrying the group's non-boundary injections, ties
   computed from the full Y-bus at that point) is the textbook option;
   it changes the reduced topology per point, which gtopt's cascade
   `system_file` swap allows but SDDP cuts keyed by bus would need to
   survive.  Second step, after 1–3 are measured on CEN.

**Validation plan.**  IEEE 39 → 18 (this note's points), then the CEN
236-bus case at ONB/3 (L2 of `--method cascade-reduced`): worst and RMS
corridor error per block before and after (1), after (1)+(2) at the
calibration block and at the neighbouring blocks, and the number of
cascade iterations (3) needs.  Acceptance: worst corridor error below the
corridor's thermal margin used by the reduced level.

## 6. What does not fix (i)

- Moving or distributing the slack: (i) is slack-independent (§3.1);
  distribution removes only (ii).
- Finer partitions help only where the dropped intra-group branches are
  electrically significant; the IEEE 39 errors sit on the HV ring
  (corridors 101, 103, 107, 108, 111, 116) whose groups have 3–5 buses.
